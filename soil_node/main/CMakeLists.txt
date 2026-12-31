idf_component_register(
    SRCS "soil_node.c"
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_adc esp_driver_gpio esp_driver_i2c esp_http_client esp_timer app_update esp_https_ota
)
