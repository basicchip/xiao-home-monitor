# coridium_oled -- core 1 status display (XIAO Expansion Base SSD1306), the
# ESP32 counterpart of bin/Examples/oled_display.bas on the RP2350's Core 1.
# Provides core1_launch() and the HUB_IPC mailbox (esp_ipc_mailbox).
idf_component_register(
    SRCS "oled_display.c"
    REQUIRES coridium_shim
    PRIV_REQUIRES esp_lcd esp_driver_i2c esp_driver_gpio
)
