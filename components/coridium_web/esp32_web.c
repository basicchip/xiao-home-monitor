// esp32_web.c -- ESP-IDF glue for the shared <?web ?> engine (CMSIS/wifi):
//   - web_printf: vsnprintf into page_buf (web_template.c's version reads
//     varargs off &format, which only works with the ARM ABI)
//   - fs_open_custom / fs_close_custom: lwIP httpd file hooks serving pages
//     from the microSD card or the built-in flash partition, rendering
//     <?web ?> templates on the way out (the ESP32 counterpart of
//     fat_serve.c's flash-FAT lookup)
//   - esp32_pages_mount, and basic_web_wifi_up (join + start httpd)

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "lwip/tcpip.h"
#include "lwip/apps/fs.h"
#include "lwip/apps/httpd.h"
#include "../../shared/web_template.h"
#include "../../shared/web_hooks.h"
#include "csample_runtime.h"

static const char *TAG = "web";

// ---- web_printf ---------------------------------------------------------------
// PAGE_BUF_SZ: web_template.h, set to 64 KB for this build in CMakeLists.txt

int32_t web_printf(const char *format, ...) {
    int room = PAGE_BUF_SZ - web_out;     // bounded, unlike the ARM version
    if (room <= 1) return 0;
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(page_buf + web_out, room, format, ap);
    va_end(ap);
    if (n < 0) return 0;
    if (n > room - 1) n = room - 1;       // truncated: keep the cursor in bounds
    web_out += n;
    return n;
}

// ---- page storage --------------------------------------------------------------
// 1. microSD card, if one mounts (XIAO ESP32-S3 Sense: SPI, CS on GPIO21) --
//    copy pages onto the card from a PC.
// 2. otherwise the read-only FAT "storage" flash partition (partitions.csv),
//    built from bin/Examples/home_*.html and written by `idf.py flash` -- the
//    plain XIAO S3 has no SD slot.
#define SD_MOUNT    "/sdcard"
#define FLASH_MOUNT "/flash"
// XIAO ESP32-S3 Sense board's own slot. The C6 build has no SD: pages come
// from the storage partition only.
#define SD_SCK   7
#define SD_MISO  8
#define SD_MOSI  9
#define SD_CS    21
static const char *s_page_root;          // NULL = no page storage mounted

static int sd_mount(void) {
#if CONFIG_IDF_TARGET_ESP32C6
    return 0;                             // no SD slot used on the C6 hub
#endif
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    spi_bus_config_t bus = {
        .mosi_io_num = SD_MOSI, .miso_io_num = SD_MISO, .sclk_io_num = SD_SCK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096,
    };
    if (spi_bus_initialize(host.slot, &bus, SDSPI_DEFAULT_DMA) != ESP_OK) return 0;
    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.gpio_cs   = SD_CS;
    dev.host_id   = host.slot;
    esp_vfs_fat_sdmmc_mount_config_t mc = { .format_if_mount_failed = false, .max_files = 4 };
    sdmmc_card_t *card;
    esp_err_t e = esp_vfs_fat_sdspi_mount(SD_MOUNT, &host, &dev, &mc, &card);
    if (e != ESP_OK) {
        spi_bus_free(host.slot);
        printf("SD: no card (%s)\n", esp_err_to_name(e));
        return 0;
    }
    printf("pages: microSD card, %llu MB\n",
           (unsigned long long)card->csd.capacity * card->csd.sector_size / (1024 * 1024));
    return 1;
}

static int flash_mount(void) {
    esp_vfs_fat_mount_config_t mc = { .format_if_mount_failed = false, .max_files = 4 };
    esp_err_t e = esp_vfs_fat_spiflash_mount_ro(FLASH_MOUNT, "storage", &mc);
    if (e != ESP_OK) {
        printf("pages: flash partition mount failed (%s)\n", esp_err_to_name(e));
        return 0;
    }
    printf("pages: built-in flash partition\n");
    return 1;
}

void esp32_pages_mount(void) {
    if (sd_mount())         s_page_root = SD_MOUNT;
    else if (flash_mount()) s_page_root = FLASH_MOUNT;
    else printf("pages: none -- only lwIP's built-in fallback pages will serve\n");
}

// Read a whole page into a heap buffer (PSRAM when available). NULL if absent.
static char *read_page(const char *name, int *len) {
    if (!s_page_root) return NULL;
    char path[128];
    snprintf(path, sizeof path, "%s/%s", s_page_root, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size < 0) { fclose(f); return NULL; }
    char *buf = heap_caps_malloc(st.st_size + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(st.st_size + 1);
    if (!buf) { fclose(f); return NULL; }
    int n = (int)fread(buf, 1, st.st_size, f);
    fclose(f);
    buf[n] = 0;
    *len = n;
    return buf;
}

// ---- lwIP httpd custom-file hooks ----------------------------------------------
// Every response is served from its own heap copy (freed in fs_close_custom),
// so overlapping requests -- a browser fetching a page and favicon at once --
// can't overwrite each other's data. Runs in the lwIP tcpip thread.
int fs_open_custom(struct fs_file *file, const char *name) {
    if (!name) return 0;
    if (name[0] == '/') name++;
    if (name[0] == 0) name = "index.html";

    const char *src = NULL;
    char *raw = NULL;
    int len = 0;

    if (name[0] == '_' && name[1] == 'v') {          // /?name CGI result ("/_v.txt")
        if (!web_cgi_buf) return 0;
        src = web_cgi_buf(&len);
    } else {
        raw = read_page(name, &len);
        if (!raw) return 0;                           // -> lwIP's built-in fsdata (404)
        int n;
        const char *r = web_render ? web_render(raw, len, &n) : NULL;
        if (r) { src = r; len = n; } else src = raw;  // not a template: serve as-is
    }

    char *out = (src == raw) ? raw : heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) out = malloc(len + 1);
    if (!out) { free(raw); return 0; }
    if (out != src) { memcpy(out, src, len); free(raw); }

    file->data       = out;
    file->len        = len;
    file->index      = len;
    file->flags      = 0;
    file->pextension = out;                           // freed in fs_close_custom
    return 1;
}

void fs_close_custom(struct fs_file *file) {
    free(file->pextension);
    file->pextension = NULL;
}

// ---- join + serve: the ESP32 counterpart of web_serve.c's basic_web_wifi_up ----
// (web_runtime.c's web_wifi_join calls this.) httpd binds to any address, so
// it's started even if the first join times out: WiFi keeps retrying in the
// background and pages serve as soon as it connects.
int basic_web_wifi_up(const char *ssid, const char *pass) {
    int rc = esp32_wifi_join(ssid, pass);
    static int started;
    if (!started) {
        LOCK_TCPIP_CORE();                            // httpd uses lwIP's raw API
        httpd_init();
        UNLOCK_TCPIP_CORE();
        if (web_cgi_register) web_cgi_register();     // /?name CGI (web_runtime.c)
        started = 1;
    }
    return rc;
}
