//////////////////////////////////////////////////////////////////////////
//
//  wifi.h -- Coridium WiFi blob: a thin C API over the pico-sdk CYW43 +
//  lwIP stack, shaped for BASIC2's hand-rolled runtime (no pico-sdk runtime
//  init).  The implementation, the cyw43/lwip/httpd objects, and the CYW43
//  firmware image are pre-built into cyw43_<chip>.o by build_blob.sh --
//  the same consumable-blob pattern as usb/tinyusb_<cpu>.o and
//  ble/blenus_nrf52840.o.
//
//  NOTE: this header is named wifi.h, NOT cyw43.h, on purpose -- the pico-sdk
//  cyw43-driver ships its own <cyw43.h>, and a same-named header on the blob
//  build's -I path shadows it (CYW43_AUTH_* etc. vanish).  BASIC2 reaches the
//  blob via the per-chip shim cyw43_<chip>.h (which just #includes this), so
//  MakeItC's dep walker still pairs the header to cyw43_<chip>.o.
//
//  Poll model (cyw43_arch_lwip_poll): the stack is pumped by wifi_poll()
//  from your main loop -- the same "drive it yourself" shape as
//  usb_cdc_pump() -> tud_task().  No RTOS, no interrupts required.
//
//  Typical use (Csample or BASIC2 bridge):
//      if (wifi_init()) ...                 // bring up the radio over SPI
//      wifi_connect("ssid", "pass");        // join an AP (WPA2)
//      wifi_httpd_start();                  // serve pages on :80
//      while (1) { wifi_poll(); ... }       // pump every pass
//
//////////////////////////////////////////////////////////////////////////
#ifndef CORIDIUM_WIFI_H
#define CORIDIUM_WIFI_H

#include <stdint.h>
#include "ble_ipc.h"

#ifdef __cplusplus
extern "C" {
#endif

// Bring up the CYW43 radio over SPI and the lwIP (NO_SYS) core.  Returns 0 on
// success, non-zero on failure.  Does the work of pico's cyw43_arch_init()
// EXPLICITLY so it does not depend on the PICO_RUNTIME_INIT_FUNC machinery that
// BASIC2's startup never runs (the SPI/init wall from the BLE attempt).
int  wifi_init(void);

// Join an access point in station mode (WPA2).  Blocks up to ~30 s while the
// radio associates + DHCP runs.  Returns 0 once connected with an IP.
int  wifi_connect(const char *ssid, const char *password);

// Bring the radio up and do a ~10 s active scan, printing each visible AP's SSID
// over the console as "[scan] <ssid>".  Diagnostic: shows what 2.4 GHz networks
// the CYW43 can actually see (it is 2.4 GHz only).  Returns 0 on success.
int  wifi_scan(void);

// Pump the CYW43 + lwIP stack once.  Call every pass of your main loop.
void wifi_poll(void);

// 1 once associated and an IPv4 address is assigned, else 0.
int  wifi_is_up(void);

// Dotted-quad IP of the default interface ("0.0.0.0" until connected).
// Points at a static buffer; copy if you need to keep it.
const char *wifi_ip(void);
uint32_t    wifi_ip_int(void);  // same IP_ADDR(a,b,c,d) format as wifi_udp_last_ip

// Start the lwIP httpd on port 80.  By default it serves the built-in lwIP
// fsdata page; the W-variant swaps in a flash-backed fs_open() to serve files
// from flash and compile BASIC on the fly (see wifi_set_fs()).
int  wifi_httpd_start(void);

// Drive the on-board status LED.  On Pico W / Pico 2 W the user LED hangs off
// the CYW43 radio, not a GPIO, so it can only be touched after wifi_init().
void wifi_led(int on);

// --- MQTT client (outbound publish) ---
// Start an MQTT connection to a broker (dotted-quad IP, plain 1883).  Returns 0
// if kicked off, <0 on error.  NON-BLOCKING -- poll wifi_mqtt_connected().
int  wifi_mqtt_connect(const char *broker_ip, int port, const char *client_id);
// 1 once the broker has accepted the connection (CONNACK received).
int  wifi_mqtt_connected(void);
// Publish a NUL-terminated payload to a topic.  qos 0/1, retain 0/1.  0 ok / <0.
int  wifi_mqtt_pub(const char *topic, const char *payload, int qos, int retain);
// Subscribe to a topic (registers the inbound callbacks on first call).  0 ok / <0.
int  wifi_mqtt_sub(const char *topic, int qos);
// Pump + fetch the latest received payload into out (<=outmax).  1 if one was waiting
// (out filled), 0 if none (out=="").  wifi_mqtt_rcv_topic() = its topic.
int  wifi_mqtt_rcv(char *out, int outmax);
const char *wifi_mqtt_rcv_topic(void);

// Leave the AP (link down, radio stays up) so the next wifi_connect() re-associates.
int  wifi_disconnect(void);

// --- background rejoin (recovers from a boot-time join failure without a
// manual power-cycle -- e.g. the board came up before the router did after a
// power outage) ---
// wifi_retry_arm: remember ssid/pass and start a slow (~once/minute) async
// rejoin, driven from wifi_poll() -- no dedicated pump needed, it rides
// whatever already calls wifi_poll() (the SysTick pump on RP2350, or any
// wifi keyword's foreground pump on RP2040).
void wifi_retry_arm(const char *ssid, const char *pass);
// Cancel a pending background retry (e.g. once fully joined by other means).
void wifi_retry_disarm(void);
// Set (weak default NULL) by the layer that owns httpd_start/CGI registration
// (web_serve.c); wifi_poll() calls it exactly once, the moment a background
// retry succeeds, so that layer can finish the bring-up the failed boot-time
// join skipped.
extern void (*wifi_on_reconnect)(void);
// Disconnect the MQTT client + reset inbound state (next mqttconnect/sub starts clean).
int  wifi_mqtt_off(void);

// --- UDP (raw lwIP) ---
// ip in IP_ADDR(a,b,c,d) format: (a<<24)|(b<<16)|(c<<8)|d.
// wifi_udp_in: bind lazily on first call; returns payload string or NULL if nothing pending.
const char *wifi_udp_in(uint16_t port);
// wifi_udp_out: send NUL-terminated s to ip:port.  0 ok / <0 error.
int         wifi_udp_out(uint32_t ip, uint16_t port, const char *s);
// wifi_udp_last_ip: sender of the last wifi_udp_in packet (IP_ADDR format).
uint32_t    wifi_udp_last_ip(void);
// wifi_udp_last_port: source PORT of the last wifi_udp_in packet -- needed
// for protocols (e.g. SSDP) that must reply to the sender's ephemeral port,
// not a fixed one. See BASIC's LASTPORT() keyword.
uint16_t    wifi_udp_last_port(void);
// wifi_http_remote_ip: source IP of the current/last HTTP CGI or <?web ?>
// template request (IP_ADDR format). See BASIC's REMOTE_IP keyword.
uint32_t    wifi_http_remote_ip(void);

// wifi_post_body: body of the last inbound HTTP POST request (e.g. a SOAP/JSON
// control payload), NUL-terminated. NULL if no POST has landed yet. See BASIC's
// POSTBODY() keyword and httpd_post_begin/_receive_data/_finished in cyw43_wifi.c
// for how it's buffered -- lwIP's httpd needs LWIP_HTTPD_SUPPORT_POST (lwipopts.h).
const char *wifi_post_body(void);

// wifi_http_get: blocking HTTP/1.0 GET to ip:port/path.
// Writes response BODY (after headers) into buf[0..bufcap-1], null-terminated.
// ip same makeip() convention as wifi_udp_out.  Returns 0 ok, <0 error/timeout.
// host may be NULL or "" for LAN requests (no Host header); supply hostname for
// virtual-hosted / Cloudflare targets.
int         wifi_http_get(uint32_t ip, uint16_t port, const char *path, const char *host, char *buf, int bufcap);

// wifi_http_post: same as wifi_http_get but sends the request line as
// "POST <path> HTTP/1.0" instead of GET -- no body (params travel in the
// query string, matching how HTTP()/Shelly/Kauf-bulb-style REST calls are
// already used from BASIC). Add a body param here if a target ever needs one.
int         wifi_http_post(uint32_t ip, uint16_t port, const char *path, const char *host, char *buf, int bufcap);

// wifi_tcp_raw: blocking raw TCP connect/send/recv/close -- NO HTTP framing,
// for devices with their own binary wire protocol on a non-HTTP port (e.g.
// TP-Link Kasa smart plugs on :9999). ONE reused buffer for both directions
// (matches HTTP()'s/UDPOUT()'s proven 3-register BASIC calling shape -- see
// basic_compile.c's do_tcpsend() for why a separate send/recv-buffer design
// didn't work): buf[0..1] is the little-endian byte count of the payload
// that follows at buf[2..]; the wire only ever sees that payload, never the
// 2-byte header itself. buf is then overwritten in place with whatever comes
// back, raw, up to WIFI_TCP_RECV_MAX -- no NUL involved either direction, so
// a payload/response containing 0x00 bytes works fine.
// Returns bytes received (0..WIFI_TCP_RECV_MAX), or <0 on connect/timeout error.
#define WIFI_TCP_RECV_MAX 256
int wifi_tcp_raw(uint32_t ip, uint16_t port, uint8_t *buf);

// Resolve a hostname to a 32-bit IP (makeip format).  Returns 0 on failure.
uint32_t wifi_resolve(const char *hostname);

// wifi_ping: ICMP echo to ip (makeip format).  Returns RTT ms on reply, -1 on timeout (2 s).
int      wifi_ping(uint32_t ip);
// wifi_rssi: RSSI of the current AP connection in dBm (typically -30 to -90).
int      wifi_rssi(void);

// --- network console (one-client raw TCP server) ---
// Byte transport for a BASIC console over WiFi; the console logic (rings,
// Ctrl-C, which core pumps) is the caller's.  Call all of these with the wifi
// lock held, from the context that pumps the stack.
typedef struct {
    int  (*room)(void);                          // free bytes the console can take now
    void (*rx)(const uint8_t *data, int len);    // deliver received bytes (never more than room())
    void (*event)(int connected);                // client connected (1) / gone (0); may be NULL
} wifi_netcon_cb_t;
// Start listening on port (once; later calls are no-ops).  0 ok / <0 error.
int  wifi_netcon_listen(uint16_t port, const wifi_netcon_cb_t *cb);
// 1 while a client is connected.
int  wifi_netcon_connected(void);
// Current client's IP, IP_ADDR format (a.b.c.d = 0xaabbccdd); 0 = none.  Pump context.
uint32_t wifi_netcon_peer(void);
// Queue up to len bytes to the client; returns bytes taken (0 = TCP queue full,
// try again later), -1 if no client.
int  wifi_netcon_write(const uint8_t *data, int len);
// Close the current client, if any.
void wifi_netcon_drop(void);
void wifi_own_core(void);           // claim the cyw43 async_context for the calling core

// --- BLE NUS (Nordic UART Service) ---
// Start BLE advertising as "BASIC-W" NUS peripheral.  Call AFTER wifi_init().
// BTstack is pumped by the same wifi_poll() call as lwIP -- no separate poll.
void wifi_ble_start(void);
// Pointer to the shared IPC struct -- Core 0 sends this to Core 1 via SIO FIFO.
ble_ipc_t *wifi_ble_ipc(void);
// Put a byte into the BLE TX ring (drained to phone within BLE_TX_POLL_MS).
int  wifi_ble_putchar(int ch);
// Get a byte from the BLE RX ring (-1 if empty).
int  wifi_ble_getchar(void);

// NTP time sync + software clock.
// wifi_ntp_sync: send an NTP query to server (dotted-quad IP or hostname),
// wait up to 5 s for a reply, set the internal software clock.  0 ok / -1 error.
int      wifi_ntp_sync(const char *server);
// wifi_get_time: seconds since Unix epoch (Jan 1 1970 UTC).  Returns 0 if
// wifi_ntp_sync has not completed successfully.
uint32_t wifi_get_time(void);

#ifdef __cplusplus
}
#endif
#endif // CORIDIUM_WIFI_H
