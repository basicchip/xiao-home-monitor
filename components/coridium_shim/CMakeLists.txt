# coridium_shim -- ESP-IDF implementation of the slice of the Coridium C
# runtime (csample_runtime.h) and CMSIS/wifi/wifi.h that home_monitor.c uses.
idf_component_register(
    SRCS "esp32_runtime.c" "esp32_wifi.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash lwip esp_driver_tsens esp_driver_gpio esp_system
)
# LASTFAULT: catch the faulting PC on its way into IDF's panic handler.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
