idf_component_register(SRCS "main.c" "market.c" "weather.c" "weather_icon.c" "location.c"
                            "voice/voice.c" "voice/relay.c" INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif esp_http_client mbedtls nvs_flash json protocomm
             wifi_provisioning bootloader_support esp_http_server esp_timer esp_driver_gpio esp_driver_i2s
             esp_hw_support esp_driver_i2c pthread)
