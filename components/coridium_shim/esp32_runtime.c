// esp32_runtime.c -- ESP-IDF side of the Coridium C runtime for home_monitor.c:
// time, delays, on-chip temperature, settings persistence (NVS). The main
// loop itself is in main/esp32_main.c.

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/temperature_sensor.h"
#include "driver/gpio.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_private/panic_internal.h"
#include "csample_runtime.h"

static const char *TAG = "runtime";

// ---- LASTFAULT: crash record across resets ------------------------------------
// Lives in RTC slow memory (.rtc_noinit): survives panic/WDT/brownout/software
// resets, garbage after power-on -- so power-on (or a bad magic) clears it.
#define LF_MAGIC 0x4C465431u    // "LFT1"
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t count;         // abnormal resets since power-up
    uint32_t pc;            // faulting PC of the last one (panics only)
    uint32_t reason;        // esp_reset_reason_t of the last one
    uint32_t panic_pc;      // set by the panic wrapper, consumed at next boot
    uint32_t panic_magic;   // == LF_MAGIC while panic_pc is fresh
} s_lf;

// Linked with -Wl,--wrap=esp_panic_handler (CMakeLists.txt): note the faulting
// PC, then hand off to IDF's handler untouched.  IRAM: the flash cache may be
// off when a panic hits.
void __real_esp_panic_handler(panic_info_t *info);
void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info) {
    s_lf.panic_pc = (uint32_t)(uintptr_t)info->addr;
    s_lf.panic_magic = LF_MAGIC;
    __real_esp_panic_handler(info);
}

static void lastfault_boot(void) {
    esp_reset_reason_t r = esp_reset_reason();
    if (r == ESP_RST_POWERON || s_lf.magic != LF_MAGIC) {
        memset(&s_lf, 0, sizeof s_lf);
        s_lf.magic = LF_MAGIC;
    }
    switch (r) {
    case ESP_RST_PANIC: case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: case ESP_RST_BROWNOUT: case ESP_RST_PWR_GLITCH:
    case ESP_RST_CPU_LOCKUP:
        s_lf.count++;
        s_lf.reason = r;
        s_lf.pc = (s_lf.panic_magic == LF_MAGIC) ? s_lf.panic_pc : 0;
        ESP_LOGW(TAG, "abnormal reset: reason %d, pc 0x%08lx, %lu since power-up",
                 (int)r, (unsigned long)s_lf.pc, (unsigned long)s_lf.count);
        break;
    default:
        break;
    }
    s_lf.panic_magic = 0;
}

int32_t LASTFAULT(int32_t n) {
    switch (n) {
    case 0:  return (int32_t)s_lf.count;
    case 1:  return s_lf.count ? (int32_t)s_lf.pc : 0;
    case 2:  return s_lf.count ? (int32_t)s_lf.reason : 0;
    default: return 0;
    }
}

// ---- time -------------------------------------------------------------------
uint32_t cpu_micros(void) { return (uint32_t)esp_timer_get_time(); }

void delay_ms(uint32_t ms) {
    TickType_t t = pdMS_TO_TICKS(ms);
    vTaskDelay((ms && !t) ? 1 : t);
}

// ---- cpu_adin(4): on-chip temperature ---------------------------------------
// home_monitor.c converts ADC ch 4 with the RP2350 sensor formula
//     vbe = raw*3300/4096 ; C = 27 - (vbe - 706)/1.721
// so hand back the raw count that formula maps to the S3's own reading.
// (The S3 sensor reads die temperature, like the RP2350's -- expect it a few
// degrees above ambient.)
static temperature_sensor_handle_t s_tsens;

int32_t cpu_adin(int32_t ch) {
    if (ch != 4) return 0;
    if (!s_tsens) {
        temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
        if (temperature_sensor_install(&cfg, &s_tsens) != ESP_OK ||
            temperature_sensor_enable(s_tsens) != ESP_OK) {
            s_tsens = NULL;
            return 0;
        }
    }
    float c = 0;
    if (temperature_sensor_get_celsius(s_tsens, &c) != ESP_OK) return 0;
    float vbe_mv = 706.0f - (c - 27.0f) * 1.721f;
    return (int32_t)(vbe_mv * 4096.0f / 3300.0f + 0.5f);
}

// ---- settings persistence: RAM shadow <-> NVS blob --------------------------
// See csample_runtime.h: SETTINGS_FLASH_ADDR resolves to this shadow, so
// home_monitor.c's memcpy-from-"flash" reads it directly. Erased-flash
// convention is kept (all 0xFF when nothing has been saved), so the file's
// SETTINGS_MAGIC check works unchanged.
uint32_t esp_settings_shadow[ESP_SETTINGS_SHADOW_BYTES / 4] __attribute__((aligned(4)));
#define NVS_NS  "home_mon"
#define NVS_KEY "settings"

static void settings_load(void) {
    memset(esp_settings_shadow, 0xFF, sizeof esp_settings_shadow);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof esp_settings_shadow;
    esp_err_t e = nvs_get_blob(h, NVS_KEY, esp_settings_shadow, &n);
    nvs_close(h);
    if (e == ESP_OK) ESP_LOGI(TAG, "settings: %u bytes from NVS", (unsigned)n);
}

// Low 2 bits of flash_addr are the RP2350 erase-control flags (bit0 skip,
// bit1 force) -- meaningless for NVS, so masked off.
int32_t WriteFlash(uint32_t flash_addr, uint32_t data_addr, uint32_t blksize) {
    flash_addr &= ~3u;
    if (flash_addr != FLASH_END || blksize > sizeof esp_settings_shadow) return -1;
    memcpy(esp_settings_shadow, (const void *)(uintptr_t)data_addr, blksize);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return -1;
    esp_err_t e = nvs_set_blob(h, NVS_KEY, esp_settings_shadow, blksize);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "settings: saved %u bytes (%s)", (unsigned)blksize, esp_err_to_name(e));
    return e == ESP_OK ? 0 : -1;
}

// ---- init: NVS + settings shadow, before home_monitor.c's setup runs --------
// XIAO ESP32-C6 antenna RF switch: GPIO3 low powers it, GPIO14 picks the
// antenna (low = on-board ceramic, high = U.FL). Unpowered, the radio has no
// antenna path at all. Define USE_EXTERNAL_ANTENNA for a U.FL antenna.
static void rf_switch_init(void) {
#if CONFIG_IDF_TARGET_ESP32C6
    gpio_reset_pin(GPIO_NUM_3);
    gpio_set_direction(GPIO_NUM_3, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_NUM_3, 0);
    gpio_reset_pin(GPIO_NUM_14);
    gpio_set_direction(GPIO_NUM_14, GPIO_MODE_OUTPUT);
#ifdef USE_EXTERNAL_ANTENNA
    gpio_set_level(GPIO_NUM_14, 1);
#else
    gpio_set_level(GPIO_NUM_14, 0);
#endif
#endif
}

void esp32_runtime_init(void) {
    lastfault_boot();
    rf_switch_init();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    settings_load();
}
