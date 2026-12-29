// esp32_main.c -- ESP-IDF entry point for home_monitor.c: the counterpart of
// CMSIS/wifi/web_runtime.c's main_embedded() on the RP2350 build.
//   setup: NVS/settings, page storage (SD card or flash), then home_monitor.c's web_user_setup()
//          (which calls web_wifi_join -> join + start httpd)
//   loop:  1 s idle wait, then web_user_loop()
// Pages are served from the lwIP tcpip task in the meantime -- the same
// arrangement as the RP2350, where httpd runs from the SysTick interrupt.

#include "sdkconfig.h"
#include "csample_runtime.h"
#include "../shared/web_runtime.h"

void esp32_pages_mount(void);                 // coridium_web/esp32_web.c: SD card, else flash

// Run/idle accounting -- same model as web_runtime.c's tracked_wait (BASIC's
// RUNTIME()/IDLETIME(): idle = time inside the loop's one WAIT). The counters
// themselves are defined in web_runtime.c.
extern uint32_t g_total_idle_ms, g_total_run_ms;
static uint32_t s_last_wait_update_us;

static void tracked_wait(uint32_t ms) {
    g_total_run_ms  += (cpu_micros() - s_last_wait_update_us) / 1000;
    g_total_idle_ms += ms;
    g_total_run_ms  += ms;
    delay_ms(ms);
    s_last_wait_update_us = cpu_micros();
}

void app_main(void) {
    esp32_runtime_init();
    printf("\nC web server -- " CONFIG_IDF_TARGET "\n");
    esp32_pages_mount();
    web_user_setup();
    s_last_wait_update_us = cpu_micros();
    while (1) {
        tracked_wait(1000);
        web_user_loop();
    }
}
