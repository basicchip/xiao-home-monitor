// esp32_wifi.c -- ESP-IDF implementation of the CMSIS/wifi/wifi.h calls that
// home_monitor.c uses, matching CMSIS/wifi/cyw43_wifi.c's behavior:
//   - IPs are IP_ADDR(a,b,c,d) format: (a<<24)|(b<<16)|(c<<8)|d
//   - wifi_http_get/post: HTTP/1.0, Connection: close, headers stripped, body
//     NUL-terminated in buf (truncated to bufcap-1); 0 = server closed cleanly,
//     -1 = error/timeout (whatever arrived is still in buf). g_http_timeout_ms.
//   - wifi_udp_in(port): non-blocking; returns a packet or NULL; rebinds when
//     the port changes.
//   - wifi_ntp_sync: one SNTP query, 5 s timeout; wifi_get_time() = unix secs,
//     0 until the first sync succeeds.
//   - WiFi rejoins in the background forever after a drop (RP2350 behavior).
// Uses BSD sockets (lwIP's socket layer) instead of the raw lwIP API: these
// calls block the caller, which on the RP2350 spins wifi_poll(); here the
// network stack runs in its own task, so blocking a socket is the natural fit.

#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "../../shared/wifi.h"
#include "csample_runtime.h"

static const char *TAG = "wifi";

// ---- WiFi join / background rejoin -------------------------------------------
#define GOT_IP_BIT BIT0
static EventGroupHandle_t s_events;
static uint32_t s_my_ip;                // IP_ADDR format, 0 while down

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        // reason codes: 2 AUTH_EXPIRE (weak signal / no antenna), 15 / 204
        // handshake timeout (usually wrong password), 201 NO_AP_FOUND
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(s_events, GOT_IP_BIT);
        s_my_ip = 0;
        ESP_LOGW(TAG, "disconnected, reason %d (rssi %d) -- retrying", d->reason, d->rssi);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_my_ip = lwip_ntohl(ev->ip_info.ip.addr);
        printf("My IP: " IPSTR "\n", IP2STR(&ev->ip_info.ip));
        xEventGroupSetBits(s_events, GOT_IP_BIT);
    }
}

#define JOIN_TIMEOUT_MS 30000

// Join only; esp32_web.c's basic_web_wifi_up() calls this, then starts httpd.
int esp32_wifi_join(const char *ssid, const char *pass) {
    if (!s_events) {
        s_events = xEventGroupCreate();
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        esp_netif_create_default_wifi_sta();
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }
    wifi_config_t wc = { 0 };
    snprintf((char *)wc.sta.ssid, sizeof wc.sta.ssid, "%s", ssid);
    snprintf((char *)wc.sta.password, sizeof wc.sta.password, "%s", pass);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));

    printf("WiFi: joining %s ...\n", ssid);
    ESP_ERROR_CHECK(esp_wifi_start());
    EventBits_t b = xEventGroupWaitBits(s_events, GOT_IP_BIT, pdFALSE, pdTRUE,
                                        pdMS_TO_TICKS(JOIN_TIMEOUT_MS));
    if (b & GOT_IP_BIT) return 0;
    printf("WiFi bring-up failed -- still retrying in the background\n");
    return -1;
}

int wifi_is_up(void)          { return s_my_ip != 0; }
uint32_t wifi_ip_int(void)    { return s_my_ip; }

int wifi_rssi(void) {
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

// ---- helpers ----------------------------------------------------------------
static void to_sockaddr(struct sockaddr_in *sa, uint32_t ip, uint16_t port) {
    memset(sa, 0, sizeof *sa);
    sa->sin_family      = AF_INET;
    sa->sin_port        = lwip_htons(port);
    sa->sin_addr.s_addr = lwip_htonl(ip);     // IP_ADDR format -> network order
}

static void set_timeouts(int s, uint32_t ms) {
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

// ---- HTTP client -----------------------------------------------------------------
uint32_t g_http_timeout_ms = 10000;

static int connect_timeout(int s, const struct sockaddr_in *sa, uint32_t ms) {
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    int rc = connect(s, (const struct sockaddr *)sa, sizeof *sa);
    if (rc < 0 && errno != EINPROGRESS) return -1;
    if (rc < 0) {
        fd_set w; FD_ZERO(&w); FD_SET(s, &w);
        struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
        if (select(s + 1, NULL, &w, NULL, &tv) <= 0) return -1;
        int soerr = 0; socklen_t len = sizeof soerr;
        getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &len);
        if (soerr) return -1;
    }
    fcntl(s, F_SETFL, fl);
    return 0;
}

static int http_method(const char *method, uint32_t ip, uint16_t port, const char *path,
                       const char *host, char *buf, int cap) {
    if (cap > 0) buf[0] = 0;
    char req[512];
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.0\r\n", method, path);
    if (host && *host) n += snprintf(req + n, sizeof req - n, "Host: %s\r\n", host);
    n += snprintf(req + n, sizeof req - n, "Connection: close\r\n\r\n");
    if (n >= (int)sizeof req) n = sizeof req - 1;

    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return -1;
    struct sockaddr_in sa;
    to_sockaddr(&sa, ip, port);
    int64_t deadline = esp_timer_get_time() + (int64_t)g_http_timeout_ms * 1000;
    if (connect_timeout(s, &sa, g_http_timeout_ms) < 0) { close(s); return -1; }

    int status = -1, len = 0, hdr = 0;            // hdr: progress through "\r\n\r\n"
    static const char pat[4] = { '\r', '\n', '\r', '\n' };
    if (send(s, req, n, 0) == n) {
        char chunk[256];
        while (1) {
            int64_t left_us = deadline - esp_timer_get_time();
            if (left_us <= 0) break;                  // timeout -> -1, keep what arrived
            set_timeouts(s, (uint32_t)(left_us / 1000) + 1);
            int r = recv(s, chunk, sizeof chunk, 0);
            if (r == 0) { status = 0; break; }        // server closed: done
            if (r < 0) break;
            for (int i = 0; i < r; i++) {
                char c = chunk[i];
                if (hdr < 4) hdr = (c == pat[hdr]) ? hdr + 1 : (c == '\r' ? 1 : 0);
                else if (len < cap - 1) buf[len++] = c;
            }
        }
    }
    close(s);
    if (cap > 0) buf[len] = 0;
    return status;
}

int wifi_http_get(uint32_t ip, uint16_t port, const char *path, const char *host, char *buf, int cap) {
    return http_method("GET", ip, port, path, host, buf, cap);
}
int wifi_http_post(uint32_t ip, uint16_t port, const char *path, const char *host, char *buf, int cap) {
    return http_method("POST", ip, port, path, host, buf, cap);
}

// Source IP of the current web request (IP_ADDR format) -- written by the
// local patch in coridium_web/lwip_httpd/httpd.c (CMSIS/wifi/httpd_remoteip.patch).
uint32_t g_http_remote_ip;
uint32_t wifi_http_remote_ip(void) { return g_http_remote_ip; }

// ---- UDP ----------------------------------------------------------------------------
static int      s_udp_rx = -1, s_udp_tx = -1;
static uint16_t s_udp_rx_port, s_udp_last_port;
static uint32_t s_udp_last_ip;
static char     s_udp_buf[256];

const char *wifi_udp_in(uint16_t port) {
    if (s_udp_rx < 0 || s_udp_rx_port != port) {
        if (s_udp_rx >= 0) close(s_udp_rx);
        s_udp_rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s_udp_rx < 0) return NULL;
        int one = 1;
        setsockopt(s_udp_rx, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(s_udp_rx, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
        struct sockaddr_in sa;
        to_sockaddr(&sa, 0, port);                    // INADDR_ANY
        if (bind(s_udp_rx, (struct sockaddr *)&sa, sizeof sa) < 0) {
            close(s_udp_rx); s_udp_rx = -1; return NULL;
        }
        fcntl(s_udp_rx, F_SETFL, fcntl(s_udp_rx, F_GETFL, 0) | O_NONBLOCK);
        s_udp_rx_port = port;
    }
    struct sockaddr_in from; socklen_t fl = sizeof from;
    int r = recvfrom(s_udp_rx, s_udp_buf, sizeof s_udp_buf - 1, 0, (struct sockaddr *)&from, &fl);
    if (r < 0) return NULL;
    s_udp_buf[r]    = 0;
    s_udp_last_ip   = lwip_ntohl(from.sin_addr.s_addr);
    s_udp_last_port = lwip_ntohs(from.sin_port);
    return s_udp_buf;
}

int wifi_udp_out(uint32_t ip, uint16_t port, const char *str) {
    if (s_udp_tx < 0) {
        s_udp_tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s_udp_tx < 0) return -1;
        int one = 1;
        setsockopt(s_udp_tx, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    }
    struct sockaddr_in sa;
    to_sockaddr(&sa, ip, port);
    int len = (int)strlen(str);
    return sendto(s_udp_tx, str, len, 0, (struct sockaddr *)&sa, sizeof sa) == len ? 0 : -1;
}

uint32_t wifi_udp_last_ip(void)   { return s_udp_last_ip; }
uint16_t wifi_udp_last_port(void) { return s_udp_last_port; }

// ---- NTP ----------------------------------------------------------------------------
static uint32_t s_ntp_base_unix;
static int64_t  s_ntp_sync_us;

int wifi_ntp_sync(const char *server) {
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
    if (getaddrinfo(server, "123", &hints, &res) != 0 || !res) return -1;
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) { freeaddrinfo(res); return -1; }
    set_timeouts(s, 5000);

    uint8_t pkt[48] = { 0x1B };                       // LI=0, VN=3, Mode=3 (client)
    int ok = sendto(s, pkt, sizeof pkt, 0, res->ai_addr, res->ai_addrlen) == sizeof pkt;
    freeaddrinfo(res);
    if (ok) ok = recv(s, pkt, sizeof pkt, 0) >= 48;
    close(s);
    if (!ok) return -1;

    uint32_t secs_1900 = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) |
                         ((uint32_t)pkt[42] << 8)  |  (uint32_t)pkt[43];
    if (!secs_1900) return -1;
    s_ntp_base_unix = secs_1900 - 2208988800u;        // 1900 -> 1970 epoch
    s_ntp_sync_us   = esp_timer_get_time();
    return 0;
}

uint32_t wifi_get_time(void) {
    if (!s_ntp_base_unix) return 0;
    return s_ntp_base_unix + (uint32_t)((esp_timer_get_time() - s_ntp_sync_us) / 1000000);
}
