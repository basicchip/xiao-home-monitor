// csample_runtime.h -- ESP32 stand-in for CMSIS/include/csample_runtime.h.
//
// Supplies just what CMSIS/home_monitor.c uses from the Coridium C runtime,
// so that file compiles unchanged on ESP-IDF. Deliberately pulls in NO lwIP
// or ESP-IDF headers: CMSIS/wifi (on home_monitor.c's include path) has its
// own lwipopts.h, which must never be picked up by IDF's lwIP.
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t cpu_micros(void);              // esp_timer, truncated to 32 bits like the RP2350's micros()
void     delay_ms(uint32_t ms);         // FreeRTOS delay
int32_t  cpu_adin(int32_t ch);          // ch 4 = on-chip temperature, as RP2350-style raw ADC counts
int32_t  WriteFlash(uint32_t flash_addr, uint32_t data_addr, uint32_t blksize);

// LASTFAULT(n) -- breakpoint.h's crash record.  The ESP32 keeps none here, so it
// reads 0 = "none", same as a CPU with no record (Last Fault tile shows "none").
static inline int32_t LASTFAULT(int32_t n) { (void)n; return 0; }

#define TIMER  (cpu_micros())
#define WAIT   delay_ms

// CMSIS/wifi/web_runtime.c is compiled as-is for its CGI + symbol backend;
// its main_embedded() is never called here (app_main replaces it) but still
// has to compile and link, so its bare-metal bring-up calls are no-ops.
static inline void SystemInit(void) { }
static inline void UART_init(int port, int baud) { (void)port; (void)baud; }
int  basic_web_wifi_up(const char *ssid, const char *pass);   // esp32_web.c
int  esp32_wifi_join(const char *ssid, const char *pass);     // esp32_wifi.c
void esp32_runtime_init(void);                                // esp32_runtime.c

// Settings persistence: home_monitor.c reads its settings with a plain memcpy
// from SETTINGS_FLASH_ADDR (= FLASH_END - 2*WRFLASH_BLOCK_SIZE) and saves with
// WriteFlash(). Here that "flash" address is a RAM shadow loaded from NVS at
// boot, and WriteFlash() to it writes the shadow back to NVS.
// Dual core: compile in home_monitor.c's Core 1 status-display support (its
// HAS_SECOND_CPU && CORE0 blocks). write_shared_status() fills the HUB_IPC
// mailbox at IPC_ADDR -- on the RP2350 that's SCRATCH_X at 0x20080000, here
// an ordinary RAM buffer -- and core1_launch() starts the display task on
// core 1. Both live in components/coridium_oled.
#define HAS_SECOND_CPU 1
#define CORE0          1
extern uint8_t esp_ipc_mailbox[];
#define IPC_ADDR ((uint32_t)(uintptr_t)esp_ipc_mailbox)
void core1_launch(void);

#define ESP_SETTINGS_SHADOW_BYTES 1024
extern uint32_t esp_settings_shadow[ESP_SETTINGS_SHADOW_BYTES / 4];
#define WRFLASH_BLOCK_SIZE 0
#define FLASH_END ((uint32_t)(uintptr_t)esp_settings_shadow)

#ifdef __cplusplus
}
#endif
