idf_component_register(
    SRCS "main.c" "ui.c" "market.c" "ticker_widget.c" "widgets_config.c"
         "audio.c" "wake.c" "auth.c" "realtime.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif esp_http_client esp_timer mbedtls nvs_flash json protocomm
             wifi_provisioning bootloader_support)
