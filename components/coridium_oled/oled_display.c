// oled_display.c -- core 1 hub status display for the XIAO Expansion Base's
// 0.96" SSD1306 (128x64, I2C). C port of bin/Examples/oled_display.bas, which
// runs on Core 1 of the RP2350 hub.
//
// Same arrangement as the RP2350: home_monitor.c (core 0) fills the HUB_IPC.bas
// mailbox every main-loop pass via write_shared_status(), writing the seq byte
// last; this task redraws only when seq changes. On the RP2350 the mailbox is
// SCRATCH_X SRAM at 0x20080000 and Core 1 runs a separate BASIC image; here it
// is an ordinary RAM buffer (esp_ipc_mailbox, = IPC_ADDR via csample_runtime.h)
// and core 1 runs this FreeRTOS task, started by home_monitor.c's existing
// core1_launch() call.
//
// Layout (as oled_display.bas): 2 columns x 8 rows of "NAME:VALUE" cells.
// LR / LN / KAUF light states pinned first, then one cell per node -- its
// temperature for a sensor node, else UP/DN. The Expansion Base's button
// scrolls the node list a page at a time (wrapping), for when there are more
// nodes than fit.

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_ssd1306.h"
#include "esp_log.h"
#include "csample_runtime.h"
#include "font5x7.h"

static const char *TAG = "oled";

// ---- XIAO Expansion Base wiring (XIAO ESP32-S3 pin numbers) ------------------
// XIAO pins D4/D5/D1 -- same Expansion Base wiring, different GPIO per chip
#if CONFIG_IDF_TARGET_ESP32C6
#define OLED_SDA    22         // D4
#define OLED_SCL    23         // D5
#else
#define OLED_SDA    5          // D4
#define OLED_SCL    6          // D5
#endif
#define OLED_ADDR   0x3C
#if CONFIG_IDF_TARGET_ESP32C6
#define OLED_BTN    1          // D1 -- user button, active low
#else
#define OLED_BTN    2          // D1 -- user button, active low
#endif
#define OLED_W      128
#define OLED_H      64

// ---- HUB_IPC.bas mailbox layout (must match home_monitor.c) -------------------
#define IPC_MAX_NODES  16         // = home_monitor.c MAX_NODES and HUB_IPC.bas -- home_monitor writes this many records
#define IPC_NODE_SZ    13
#define IPC_NODES_OFF  8
#define IPC_NO_TEMP    255
uint8_t esp_ipc_mailbox[IPC_NODES_OFF + IPC_MAX_NODES * IPC_NODE_SZ] __attribute__((aligned(4)));

// ---- framebuffer: SSD1306 page format (8 pages x 128 columns, bit0 = top) ------
#define GRID_ROWS     (OLED_H / FONT_H)          // 8
#define HDR_CELLS     3                          // LR / LN / KAUF
#define VISIBLE_NODES (2 * GRID_ROWS - HDR_CELLS)
static uint8_t fb[OLED_H / 8][OLED_W];

static void fb_text(int x, int page, const char *s) {
    for (; *s && x + FONT_W <= OLED_W; s++, x += FONT_W + 1) {
        int c = (unsigned char)*s;
        if (c >= 'a' && c <= 'z') c -= 32;       // font folds lowercase, as FONT5X7.bas
        if (c < 0x20 || c > 0x5F) c = ' ';
        memcpy(&fb[page][x], font5x7[c - 0x20], FONT_W);
    }
}

static void draw_cell(int idx, const char *text) {
    int col = idx / GRID_ROWS, row = idx % GRID_ROWS;
    if (col > 1) return;
    fb_text(col * (OLED_W / 2), row, text);
}

// ---- mailbox snapshot ----------------------------------------------------------
static int node_count, lr_state, lanai_state, kauf_state, scroll_top;

static const char *onoff(int s) { return s ? "ON" : "off"; }

static void draw_status(esp_lcd_panel_handle_t panel) {
    int max_top = node_count - VISIBLE_NODES;
    if (max_top < 0) max_top = 0;
    if (scroll_top > max_top) scroll_top = 0;    // single button: wrap to the top

    memset(fb, 0, sizeof fb);
    char cell[24];
    int idx = 0;
    snprintf(cell, sizeof cell, "LR:%s",   onoff(lr_state));    draw_cell(idx++, cell);
    snprintf(cell, sizeof cell, "LN:%s",   onoff(lanai_state)); draw_cell(idx++, cell);
    snprintf(cell, sizeof cell, "KAUF:%s", onoff(kauf_state));  draw_cell(idx++, cell);

    for (int i = scroll_top; i < node_count && idx < 2 * GRID_ROWS; i++) {
        const uint8_t *rec = esp_ipc_mailbox + IPC_NODES_OFF + i * IPC_NODE_SZ;
        char role[IPC_NODE_SZ];
        memcpy(role, rec, IPC_NODE_SZ - 2);
        role[IPC_NODE_SZ - 2] = 0;               // record is NUL-terminated; belt + braces
        int tb = rec[IPC_NODE_SZ - 1];
        if (tb != IPC_NO_TEMP) snprintf(cell, sizeof cell, "%s:%d", role, tb);
        else                   snprintf(cell, sizeof cell, "%s:%s", role, rec[IPC_NODE_SZ - 2] ? "UP" : "DN");
        draw_cell(idx++, cell);
    }
    esp_lcd_panel_draw_bitmap(panel, 0, 0, OLED_W, OLED_H, fb);
}

// ---- display init + task ----------------------------------------------------------
static esp_lcd_panel_handle_t oled_init(void) {
    i2c_master_bus_handle_t bus;
    i2c_master_bus_config_t bc = {
        .i2c_port = -1, .sda_io_num = OLED_SDA, .scl_io_num = OLED_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bc, &bus) != ESP_OK) return NULL;

    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_io_i2c_config_t ioc = {
        .dev_addr = OLED_ADDR, .scl_speed_hz = 400000,
        .control_phase_bytes = 1, .dc_bit_offset = 6,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8,
    };
    if (esp_lcd_new_panel_io_i2c(bus, &ioc, &io) != ESP_OK) return NULL;

    esp_lcd_panel_handle_t panel;
    esp_lcd_panel_ssd1306_config_t vc = { .height = OLED_H };
    esp_lcd_panel_dev_config_t pc = { .bits_per_pixel = 1, .reset_gpio_num = -1, .vendor_config = &vc };
    if (esp_lcd_new_panel_ssd1306(io, &pc, &panel) != ESP_OK) return NULL;
    if (esp_lcd_panel_reset(panel) != ESP_OK || esp_lcd_panel_init(panel) != ESP_OK) return NULL;
    esp_lcd_panel_disp_on_off(panel, true);
    return panel;
}

static void oled_task(void *arg) {
    (void)arg;
    esp_lcd_panel_handle_t panel = oled_init();
    if (!panel) {
        ESP_LOGW(TAG, "no SSD1306 at 0x%02X on SDA %d / SCL %d -- display task exiting",
                 OLED_ADDR, OLED_SDA, OLED_SCL);
        vTaskDelete(NULL);
    }
    gpio_config_t btn = { .pin_bit_mask = 1ULL << OLED_BTN, .mode = GPIO_MODE_INPUT,
                          .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&btn);
    memset(fb, 0, sizeof fb);
    esp_lcd_panel_draw_bitmap(panel, 0, 0, OLED_W, OLED_H, fb);

    uint8_t last_seq = 0;
    int btn_held = 0;
    while (1) {
        int dirty = 0;
        uint8_t seq = *(volatile uint8_t *)esp_ipc_mailbox;
        if (seq != 0 && seq != last_seq) {
            __sync_synchronize();                 // payload was written before seq
            last_seq    = seq;
            node_count  = esp_ipc_mailbox[1];
            if (node_count > IPC_MAX_NODES) node_count = IPC_MAX_NODES;
            lr_state    = esp_ipc_mailbox[2];
            lanai_state = esp_ipc_mailbox[3];
            kauf_state  = esp_ipc_mailbox[4];
            dirty = 1;
        }
        if (gpio_get_level(OLED_BTN) == 0) {      // edge-triggered: one page per press
            if (!btn_held) { scroll_top += VISIBLE_NODES; dirty = 1; }
            btn_held = 1;
        } else {
            btn_held = 0;
        }
        if (dirty) draw_status(panel);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// Called by home_monitor.c's web_user_setup() (HAS_SECOND_CPU && CORE0 block).
void core1_launch(void) {
    static int launched;
    if (launched) return;
    launched = 1;
#if CONFIG_FREERTOS_UNICORE
    xTaskCreate(oled_task, "oled", 4096, NULL, 2, NULL);               // C6: one core
#else
    xTaskCreatePinnedToCore(oled_task, "oled", 4096, NULL, 2, NULL, 1);
#endif
}
