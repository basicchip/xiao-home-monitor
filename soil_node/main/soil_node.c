// soil_node.c -- Seeed XIAO ESP32-C6 soil moisture node.
//
// Port of soil_moisture.bas (Coridium ARMbasic).  That node is an RP2040W powered up
// on demand by an LPC812 wake controller, because the Pico W can't sleep
// cheaply.  The C6 can: each cycle is a fresh boot out of deep sleep (~15 uA
// board level), so there is no wake controller and no DONE pin.
//
// One cycle:
//   1. battery check first -- below VBAT_LOW_MV, sleep again without powering
//      the sensor or the radio
//   2. power the sensor from a GPIO, wait for it to settle, average a few reads,
//      power it off (before WiFi, so radio bursts don't disturb the ADC).
//      MCP9800 temperature is read in the same window: a one-shot conversion
//      runs while the soil sensor settles, and the read comes before the
//      radio warms the board
//   3. join WiFi (fast path: last cycle's AP channel/BSSID kept in RTC memory)
//   4. OTA check, before the pushes so a cycle cut short can't skip it:
//      GET http://OTA_HOST/<node>.ver; if it names a newer version than
//      PROJECT_VER, fetch <node>.bin into the other OTA slot and reboot
//   5. push pct / raw / f / vbat / rssi / counters to the hub, then
//      /?<node>_checkin
//   6. deep sleep for SLEEP_SECONDS -- or SERVICE_SLEEP_S during a service
//      window: SERVICE_WINDOW_S of quick cycles after a power-up (cell pulled,
//      R button), and a few after an OTA install, so a new release, RSSI or a
//      placement check shows up in seconds instead of an hour.  Not after a
//      brownout: a sagging cell shouldn't then run a high duty cycle.
//
// Counters, pushed every cycle: <node>_boots = resets other than deep-sleep
// wakes (NVS, survives power loss), <node>_rst = the last such reset reason
// (esp_reset_reason_t: 1 power-on, 3 software/OTA, 4 panic, 5-7 watchdogs,
// 9 brownout), <node>_wakes = cycles since that reset (RTC memory).
//
// OTA release: any plain web server on the LAN serves <node>.ver and <node>.bin
// from one folder (e.g. `python3 -m http.server 8070` on a Raspberry Pi).
//   Bump PROJECT_VER in CMakeLists.txt, idf.py build, then upload the .bin
//   FIRST and the .ver second, so no node sees the new number before the image:
//     scp build/soil_node.bin user@your-server:fw/soil2.bin
//     ssh user@your-server "echo 2 > fw/soil2.ver"
//   Plain HTTP and no image signature: fine on a home LAN you trust, but anyone
//   on that network could serve a node firmware.
//   A freshly installed image runs PENDING_VERIFY: it marks itself good once a
//   cycle gets a push through to the hub, and rolls back to the old image if
//   it can't (no WiFi, no hub, or the awake guard fires).  A panic reset rolls
//   back by itself in the bootloader.
// A one-shot timer forces deep sleep after MAX_AWAKE_MS whatever happens, so a
// hung join or push costs one cycle's power, not the battery (the LPC812 gave
// that for free by cutting power).
//
// Readings are reported in the RP2040 node's units: raw is a 12-bit count
// against 3.3 V (computed from calibrated mV), so SOIL_DRY_RAW/SOIL_WET_RAW and
// the hub's history stay comparable between the two nodes.
//
// Wiring (XIAO ESP32-C6 pads):
//   A0 / GPIO0  <- battery divider midpoint (1M / 1M from BAT+ to GND, 100 nF
//                  from A0 to GND; ~2 uA, versus ~20 uA for 100k / 100k)
//   The 3-wire capacitive sensor plugs straight onto D1-D3 (AOUT, VCC, GND):
//   A1 / GPIO1  <- sensor AOUT
//   D2 / GPIO2  -> sensor VCC (sensor draws ~5 mA; an LP pin, so it can be held
//                  low through deep sleep)
//   D3 / GPIO21 -> sensor GND, driven low while awake.  Floats in deep sleep
//                  (not an LP pin), harmless with VCC held low.  The pin's
//                  ~0.1 V drop at 5 mA shifts raw a little; calibration absorbs it.
//   D9 / GPIO20 <-> MCP9800 SDA   (the premade temp board's pinout)
//   D8 / GPIO19 -> MCP9800 SCL
//   The MCP9800 is run in shutdown + one-shot, so it idles at ~1 uA whether its
//   board is powered from 3V3 or switched with D2.
//   Mount the MCP9800 board ~3/4" from the XIAO, or it reads the board's heat.
//   GPIO3, GPIO14 are the on-board RF switch (enable / antenna select).

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "driver/i2c_master.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"
#include "esp_app_desc.h"
#include <stdlib.h>

// ---- site settings ---------------------------------------------------------
// WiFi credentials: copy main/home_creds.example.h to main/home_creds.h (not
// committed).  It can also override HUB_IP and OTA_HOST.
#if __has_include("home_creds.h")
#include "home_creds.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID   "YOUR_SSID"
#define WIFI_PASS   "YOUR_PASSWORD"
#endif

#ifndef HUB_IP
#define HUB_IP      "192.168.1.42"      // NODE_COMMON.bas home_server
#endif

// CGI names on the hub: <NODE>_pct, <NODE>_raw, <NODE>_vbat, <NODE>_rssi,
// <NODE>_checkin.  The hub (home_monitor.bas) only knows soil1 so far.
#define NODE        "soil2"

// #define TESTING                       // short cycles for the bench
#ifdef TESTING
#define SLEEP_SECONDS       15
#else
#define SLEEP_SECONDS       3600        // soil moisture barely moves except while raining
#endif
#define LOW_BATT_SLEEP_S    (4 * 3600)  // back off further when the battery is low
#define SERVICE_WINDOW_S    600         // quick cycles for this long after a power-up
#define SERVICE_SLEEP_S     15          // ... at this period
#define SERVICE_AFTER_OTA   3           // quick cycles after an OTA install
#define MAX_AWAKE_MS        30000       // hard cap on one cycle, whatever hangs
#define OTA_AWAKE_MS        120000      // cap while an OTA download runs (~1.1 MB)

#ifndef OTA_HOST
#define OTA_HOST    "192.168.1.252:8070"    // LAN file server holding <node>.ver / .bin
#endif

// ---- pins ------------------------------------------------------------------
#define SOIL_ADC_CHAN       ADC_CHANNEL_1   // A1 / GPIO1
#define VBAT_ADC_CHAN       ADC_CHANNEL_0   // A0 / GPIO0
#define SENSOR_GND_GPIO     GPIO_NUM_21     // D3
#define SENSOR_PWR_GPIO     GPIO_NUM_2      // D2
#define RF_SW_EN_GPIO       GPIO_NUM_3      // low = RF switch powered
#define RF_ANT_SEL_GPIO     GPIO_NUM_14     // low = on-board ceramic, high = U.FL
// #define USE_EXTERNAL_ANTENNA
#define I2C_SDA_GPIO        GPIO_NUM_20     // D9
#define I2C_SCL_GPIO        GPIO_NUM_19     // D8
#define MCP9800_ADDR        0x48            // A0 part; MCP9800A5 = 0x4D

// ---- calibration (RP2040-equivalent 12-bit counts, see header) -------------
#define SOIL_DRY_RAW        2600    // TODO calibrate: dry air
#define SOIL_WET_RAW        1300    // TODO calibrate: wet soil / water
#define VBAT_DIVIDER        2       // 1M / 1M
#define VBAT_LOW_MV         3400    // 14500 Li-ion: ~3.6 V at rest is already near-empty

// Same settle logic as soil_moisture.bas: these sensors have their own
// oscillator that takes a variable time to settle after power-up.
#define SOIL_SETTLE_TOLERANCE   20
#define SOIL_SETTLE_STABLE_N    3
#define SOIL_SETTLE_POLL_MS     100
#define SOIL_SETTLE_MAX_MS      5000
#define SOIL_SAMPLES            8
#define SOIL_SAMPLE_GAP_MS      10

// MCP9800: register 0 = ambient (12-bit left-justified, 1/16 C per LSB),
// register 1 = config.  0x61 = 12-bit + shutdown; setting bit 7 (one-shot)
// while shut down starts a single conversion, 240 ms typ at 12 bits, after
// which the part drops back to ~1 uA shutdown on its own.
#define MCP9800_REG_TEMP    0x00
#define MCP9800_REG_CONFIG  0x01
#define MCP9800_CFG_SHDN    0x61
#define MCP9800_CFG_ONESHOT 0xE1
#define MCP9800_CONV_MS     300
#define TEMP_UNKNOWN        -999            // hub's SOIL_UNKNOWN: shows "?"

#define WIFI_JOIN_FAST_MS   6000    // with saved channel/BSSID
#define WIFI_JOIN_FULL_MS   12000   // after a full scan
#define HTTP_TIMEOUT_MS     3000

static const char *TAG = "soil";

// Survive deep sleep (RTC slow memory); zeroed on power-up.
RTC_DATA_ATTR static uint32_t cycle_count;
RTC_DATA_ATTR static uint8_t  saved_bssid[6];
RTC_DATA_ATTR static uint8_t  saved_channel;     // 0 = none saved
RTC_DATA_ATTR static uint32_t service_left;      // quick cycles still to run
RTC_DATA_ATTR static uint32_t last_rst;          // esp_reset_reason_t of the last non-sleep reset

static uint32_t boot_count;                      // NVS "soil"/"boots"

static uint32_t next_sleep_s(void)
{
    return service_left ? SERVICE_SLEEP_S : SLEEP_SECONDS;
}

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t adc_cali;
static EventGroupHandle_t wifi_events;
#define GOT_IP_BIT  BIT0

// ---------------------------------------------------------------------------

static void sleep_now(uint32_t seconds)
{
    // Sensor off and RF switch unpowered through sleep.  Both are LP pins
    // (GPIO0-7), so their levels can be held while the digital domain is off.
    gpio_set_level(SENSOR_PWR_GPIO, 0);
    rtc_gpio_hold_en(SENSOR_PWR_GPIO);
    gpio_set_level(RF_SW_EN_GPIO, 1);
    rtc_gpio_hold_en(RF_SW_EN_GPIO);
    // Antenna select back to the on-board antenna: selecting U.FL leaves
    // current flowing through its 5.1k pull-down.
    gpio_set_level(RF_ANT_SEL_GPIO, 0);

    ESP_LOGI(TAG, "cycle %lu done, sleeping %lu s", (unsigned long)cycle_count, (unsigned long)seconds);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    esp_deep_sleep_start();
}

static bool ota_pending;     // running a just-installed image not yet proven good

// Deep-sleep wakes skip the bootloader's OTA checks
// (BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP), so an unproven image that hangs
// or can't report has to roll itself back.
static void rollback_if_pending(const char *why)
{
    if (!ota_pending) return;
    ESP_LOGE(TAG, "new firmware failed its first cycle (%s) -- rolling back", why);
    esp_ota_mark_app_invalid_rollback_and_reboot();
}

static void awake_too_long(void *arg)
{
    ESP_LOGW(TAG, "awake too long, forcing sleep");
    rollback_if_pending("awake guard");
    sleep_now(next_sleep_s());
}

static void pins_init(void)
{
    // Release the holds set before the last sleep, then drive the pins.
    rtc_gpio_hold_dis(SENSOR_PWR_GPIO);
    rtc_gpio_hold_dis(RF_SW_EN_GPIO);

    gpio_config_t out = {
        .pin_bit_mask = (1ULL << SENSOR_PWR_GPIO) | (1ULL << SENSOR_GND_GPIO) |
                        (1ULL << RF_SW_EN_GPIO) | (1ULL << RF_ANT_SEL_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out);
    gpio_set_level(SENSOR_PWR_GPIO, 0);
    gpio_set_level(SENSOR_GND_GPIO, 0);     // sensor ground
    gpio_set_level(RF_SW_EN_GPIO, 1);       // radio not needed yet
    gpio_set_level(RF_ANT_SEL_GPIO, 0);
}

static void adc_init(void)
{
    adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
    adc_oneshot_chan_cfg_t ch = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, SOIL_ADC_CHAN, &ch));
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, VBAT_ADC_CHAN, &ch));

    adc_cali_curve_fitting_config_t cal = {
        .unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cal, &adc_cali) != ESP_OK) {
        adc_cali = NULL;
        ESP_LOGW(TAG, "no ADC calibration in eFuse, using nominal scale");
    }
}

static int read_mv(adc_channel_t chan)
{
    int raw = 0, mv = 0;
    adc_oneshot_read(adc, chan, &raw);
    if (adc_cali) adc_cali_raw_to_voltage(adc_cali, raw, &mv);
    else          mv = raw * 3300 / 4095;
    return mv;
}

// RP2040-equivalent count: what AD() would read on a 3.3 V 12-bit ADC
static int read_rp_raw(adc_channel_t chan)
{
    return read_mv(chan) * 4096 / 3300;
}

static int read_soil_raw(void)
{
    int last = read_rp_raw(SOIL_ADC_CHAN), cur, diff, stable = 0, elapsed = 0, sum = 0;

    while (stable < SOIL_SETTLE_STABLE_N && elapsed < SOIL_SETTLE_MAX_MS) {
        vTaskDelay(pdMS_TO_TICKS(SOIL_SETTLE_POLL_MS));
        elapsed += SOIL_SETTLE_POLL_MS;
        cur = read_rp_raw(SOIL_ADC_CHAN);
        diff = cur > last ? cur - last : last - cur;
        stable = diff <= SOIL_SETTLE_TOLERANCE ? stable + 1 : 0;
        last = cur;
    }
    if (stable < SOIL_SETTLE_STABLE_N) ESP_LOGW(TAG, "sensor did not settle in %d ms", SOIL_SETTLE_MAX_MS);

    for (int i = 0; i < SOIL_SAMPLES; i++) {
        vTaskDelay(pdMS_TO_TICKS(SOIL_SAMPLE_GAP_MS));
        sum += read_rp_raw(SOIL_ADC_CHAN);
    }
    return sum / SOIL_SAMPLES;
}

// ---- MCP9800 ---------------------------------------------------------------

static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t mcp9800;

// Starts one 12-bit conversion; it finishes while the soil sensor settles.
static bool temp_start(void)
{
    i2c_master_bus_config_t bus = {
        .i2c_port = -1, .sda_io_num = I2C_SDA_GPIO, .scl_io_num = I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
    };
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = MCP9800_ADDR,
        .scl_speed_hz = 100000,
    };
    if (i2c_new_master_bus(&bus, &i2c_bus) != ESP_OK) return false;
    if (i2c_master_bus_add_device(i2c_bus, &dev, &mcp9800) != ESP_OK) return false;

    // one-shot only counts once in shutdown, so shut down first (a no-op
    // after the first cycle when the board stays powered)
    uint8_t cfg[2] = { MCP9800_REG_CONFIG, MCP9800_CFG_SHDN };
    esp_err_t err = i2c_master_transmit(mcp9800, cfg, 2, 50);
    if (err == ESP_OK) {
        cfg[1] = MCP9800_CFG_ONESHOT;
        err = i2c_master_transmit(mcp9800, cfg, 2, 50);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "MCP9800 not answering at 0x%02x: %s", MCP9800_ADDR, esp_err_to_name(err));
    return err == ESP_OK;
}

// Degrees F, rounded; TEMP_UNKNOWN on failure.  Releases the bus either way,
// so the pins are idle before the board's power goes off.
static int temp_read_f(bool ok, int64_t started_us)
{
    int f = TEMP_UNKNOWN;
    if (ok) {
        int64_t waited_ms = (esp_timer_get_time() - started_us) / 1000;
        if (waited_ms < MCP9800_CONV_MS) vTaskDelay(pdMS_TO_TICKS(MCP9800_CONV_MS - waited_ms));
        uint8_t reg = MCP9800_REG_TEMP, rx[2];
        if (i2c_master_transmit_receive(mcp9800, &reg, 1, rx, 2, 50) == ESP_OK) {
            int sixteenths = (int16_t)((rx[0] << 8) | rx[1]) >> 4;     // 1/16 C, signed
            int tenths_f = sixteenths * 18 / 16 + 320;                  // C*1.8+32, in 0.1 F
            f = (tenths_f + (tenths_f >= 0 ? 5 : -5)) / 10;
            ESP_LOGI(TAG, "MCP9800 %d/16 C = %d F", sixteenths, f);
        } else {
            ESP_LOGW(TAG, "MCP9800 read failed");
        }
    }
    if (mcp9800) i2c_master_bus_rm_device(mcp9800);
    if (i2c_bus) i2c_del_master_bus(i2c_bus);
    mcp9800 = NULL; i2c_bus = NULL;
    return f;
}

// clamped 0-100, same formula as soil_moisture.bas
static int soil_pct_from_raw(int raw)
{
    int pct = 100 - ((raw - SOIL_WET_RAW) * 100) / (SOIL_DRY_RAW - SOIL_WET_RAW);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

// ---- WiFi ------------------------------------------------------------------

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *c = data;
        memcpy(saved_bssid, c->bssid, 6);
        saved_channel = c->channel;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();         // keep trying until the join timeout below
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(wifi_events, GOT_IP_BIT);
    }
}

static bool wifi_join(bool use_saved)
{
    wifi_config_t cfg = { 0 };
    strncpy((char *)cfg.sta.ssid, WIFI_SSID, sizeof cfg.sta.ssid);
    strncpy((char *)cfg.sta.password, WIFI_PASS, sizeof cfg.sta.password);
    if (use_saved) {
        cfg.sta.channel = saved_channel;        // skip the all-channel scan
        cfg.sta.bssid_set = true;
        memcpy(cfg.sta.bssid, saved_bssid, 6);
    }
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    xEventGroupClearBits(wifi_events, GOT_IP_BIT);
    esp_wifi_start();

    int wait_ms = use_saved ? WIFI_JOIN_FAST_MS : WIFI_JOIN_FULL_MS;
    EventBits_t bits = xEventGroupWaitBits(wifi_events, GOT_IP_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(wait_ms));
    if (bits & GOT_IP_BIT) return true;

    esp_wifi_stop();
    return false;
}

static bool wifi_up(void)
{
    gpio_set_level(RF_SW_EN_GPIO, 0);           // power the RF switch
#ifdef USE_EXTERNAL_ANTENNA
    gpio_set_level(RF_ANT_SEL_GPIO, 1);
#endif

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);     // don't wear flash every hour
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_events = xEventGroupCreate();
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);

    if (saved_channel && wifi_join(true)) return true;
    saved_channel = 0;                          // AP moved or changed channel
    return wifi_join(false);
}

// GET http://HUB_IP<query>; the hub's CGI ignores the body.  Returns the HTTP
// status (0 = no connection).  The hub answers 200 but ends the reply in a way
// esp_http_client logs as ESP_ERR_HTTP_CONNECTION_CLOSED; the 200 is what counts.
static int push(const char *query)
{
    char url[128];
    snprintf(url, sizeof url, "http://%s%s", HUB_IP, query);
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = HTTP_TIMEOUT_MS };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    esp_err_t err = esp_http_client_perform(h);
    int status = esp_http_client_get_status_code(h);
    ESP_LOGI(TAG, "%s -> %s %d", query, esp_err_to_name(err), status);
    esp_http_client_cleanup(h);
    return status;
}

// ---- OTA -------------------------------------------------------------------

static int running_version(void)
{
    return atoi(esp_app_get_description()->version);
}

// Version number in http://OTA_HOST/<NODE>.ver, or 0 if none / unreachable
static int ota_available(void)
{
    char buf[16] = { 0 };
    int n = 0;
  for (int attempt = 0; attempt < 2 && n <= 0; attempt++) {
    esp_http_client_config_t cfg = { .url = "http://" OTA_HOST "/" NODE ".ver", .timeout_ms = HTTP_TIMEOUT_MS };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (esp_http_client_open(h, 0) == ESP_OK) {
        esp_http_client_fetch_headers(h);
        if (esp_http_client_get_status_code(h) == 200)
            n = esp_http_client_read(h, buf, sizeof buf - 1);
        esp_http_client_close(h);
    }
    esp_http_client_cleanup(h);
    if (n <= 0) ESP_LOGW(TAG, "OTA: no answer from " OTA_HOST "%s", attempt ? "" : ", retrying");
  }
    return n > 0 ? atoi(buf) : 0;
}

// Installs a newer <NODE>.bin and reboots into it; returns on no update/failure.
static void ota_check(esp_timer_handle_t guard)
{
    int mine = running_version(), avail = ota_available();
    if (avail <= mine) return;
    ESP_LOGI(TAG, "OTA: v%d available, running v%d", avail, mine);

    esp_timer_stop(guard);                      // a download outlasts MAX_AWAKE_MS
    esp_timer_start_once(guard, (uint64_t)OTA_AWAKE_MS * 1000);

    esp_http_client_config_t http = { .url = "http://" OTA_HOST "/" NODE ".bin", .timeout_ms = 10000, .keep_alive_enable = true };
    esp_https_ota_config_t ota = { .http_config = &http };
    esp_https_ota_handle_t oh;
    esp_err_t err = esp_https_ota_begin(&ota, &oh);
    if (err != ESP_OK) { ESP_LOGW(TAG, "OTA begin: %s", esp_err_to_name(err)); return; }

    // The image must itself be newer, or a .ver bumped without a new .bin
    // would download the same image every cycle.
    esp_app_desc_t desc;
    if (esp_https_ota_get_img_desc(oh, &desc) != ESP_OK || atoi(desc.version) <= mine) {
        ESP_LOGW(TAG, "OTA: %s.bin is v%s, not newer than v%d -- skipped", NODE, desc.version, mine);
        esp_https_ota_abort(oh);
        return;
    }
    while ((err = esp_https_ota_perform(oh)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) { }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(oh)) {
        ESP_LOGW(TAG, "OTA download: %s", esp_err_to_name(err));
        esp_https_ota_abort(oh);
        return;
    }
    err = esp_https_ota_finish(oh);             // validates the image, sets boot slot
    if (err != ESP_OK) { ESP_LOGW(TAG, "OTA finish: %s", esp_err_to_name(err)); return; }

    ESP_LOGI(TAG, "OTA: v%s installed, rebooting", desc.version);
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_restart();
}

// ---------------------------------------------------------------------------

void app_main(void)
{
    if (nvs_flash_init() != ESP_OK) { nvs_flash_erase(); nvs_flash_init(); }

    // A reset other than a deep-sleep wake: count it, note why, and maybe
    // open a service window.  RTC memory (cycle_count, service_left) starts
    // from zero after any such reset.
    esp_reset_reason_t why = esp_reset_reason();
    nvs_handle_t nv;
    if (nvs_open("soil", NVS_READWRITE, &nv) == ESP_OK) {
        nvs_get_u32(nv, "boots", &boot_count);
        if (why != ESP_RST_DEEPSLEEP) {
            boot_count++;
            nvs_set_u32(nv, "boots", boot_count);
            nvs_commit(nv);
        }
        nvs_close(nv);
    }
    if (why != ESP_RST_DEEPSLEEP) {
        last_rst = why;
        if (why == ESP_RST_POWERON || why == ESP_RST_EXT) service_left = SERVICE_WINDOW_S / SERVICE_SLEEP_S;
        else if (why == ESP_RST_SW)                     service_left = SERVICE_AFTER_OTA;
        else                                             service_left = 0;
    } else if (service_left) {
        service_left--;
    }
    cycle_count++;
    ESP_LOGI(TAG, "reset %d  boots %lu  wake %lu  service cycles left %lu", why,
             (unsigned long)boot_count, (unsigned long)cycle_count, (unsigned long)service_left);

    esp_ota_img_states_t ota_state;
    ota_pending = esp_ota_get_state_partition(esp_ota_get_running_partition(), &ota_state) == ESP_OK
                  && ota_state == ESP_OTA_IMG_PENDING_VERIFY;
    ESP_LOGI(TAG, "fw v%d%s", running_version(), ota_pending ? " (new, pending verify)" : "");

    const esp_timer_create_args_t guard_args = { .callback = awake_too_long, .name = "guard" };
    esp_timer_handle_t guard;
    esp_timer_create(&guard_args, &guard);
    esp_timer_start_once(guard, (uint64_t)MAX_AWAKE_MS * 1000);

    pins_init();
    adc_init();

    // 1. battery failsafe, before anything spends power
    int vbat_mv = read_mv(VBAT_ADC_CHAN) * VBAT_DIVIDER;
    ESP_LOGI(TAG, "cycle %lu  vbat = %d mV", (unsigned long)cycle_count, vbat_mv);
    if (vbat_mv < VBAT_LOW_MV) {
        ESP_LOGW(TAG, "battery low -- skipping cycle");
        sleep_now(LOW_BATT_SLEEP_S);
    }

    // 2. sensors, with the radio still off.  The MCP9800 converts while the
    //    soil sensor settles (>= 300 ms), so it rarely adds any wait.
    int64_t pwr_on_us = esp_timer_get_time();
    bool temp_ok = temp_start();
    gpio_set_level(SENSOR_PWR_GPIO, 1);
    int raw = read_soil_raw();
    int temp_f = temp_read_f(temp_ok, pwr_on_us);
    gpio_set_level(SENSOR_PWR_GPIO, 0);
    int pct = soil_pct_from_raw(raw);
    ESP_LOGI(TAG, "soil raw = %d  pct = %d  temp = %d F", raw, pct, temp_f);

    // 3. WiFi (NVS, opened above, is required by the driver even with RAM storage)
    if (!wifi_up()) {
        ESP_LOGW(TAG, "WiFi join failed");
        rollback_if_pending("no WiFi");
        sleep_now(next_sleep_s());
    }

    wifi_ap_record_t ap;
    int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;

    // 4. update check first: a cycle cut short later (slow hub, awake guard)
    //    must not cost the chance to fix the firmware.  Skipped while a new
    //    image is still proving itself -- that happens through the pushes.
    if (!ota_pending) ota_check(guard);

    // 5. pushes, then check in so the hub lists this node on its diag page
    char q[64];
    int ok = 0;
    snprintf(q, sizeof q, "/?" NODE "_pct=%d", pct);       ok += push(q) == 200;
    snprintf(q, sizeof q, "/?" NODE "_raw=%d", raw);       ok += push(q) == 200;
    if (temp_f != TEMP_UNKNOWN) {
        snprintf(q, sizeof q, "/?" NODE "_f=%d", temp_f);  ok += push(q) == 200;
    }
    snprintf(q, sizeof q, "/?" NODE "_vbat=%d", vbat_mv);  ok += push(q) == 200;
    snprintf(q, sizeof q, "/?" NODE "_rssi=%d", rssi);     ok += push(q) == 200;
    snprintf(q, sizeof q, "/?" NODE "_boots=%lu", (unsigned long)boot_count);   ok += push(q) == 200;
    snprintf(q, sizeof q, "/?" NODE "_rst=%lu", (unsigned long)last_rst);       ok += push(q) == 200;
    snprintf(q, sizeof q, "/?" NODE "_wakes=%lu", (unsigned long)cycle_count);  ok += push(q) == 200;
    ok += push("/?" NODE "_checkin") == 200;

    // a new image that got its readings to the hub has proven itself
    if (ota_pending) {
        if (!ok) rollback_if_pending("no push reached the hub");
        esp_ota_mark_app_valid_cancel_rollback();
        ota_pending = false;
        ESP_LOGI(TAG, "fw v%d marked good", running_version());
    }


    // 6.
    esp_wifi_disconnect();
    esp_wifi_stop();
    sleep_now(next_sleep_s());
}
