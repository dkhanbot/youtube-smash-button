idf_component_register(
    SRCS main.c lounge.c lounge_parse.c tv_state.c settings.c power.c wifi.c web.c
    INCLUDE_DIRS .
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_http_client esp_http_server
                  esp_https_ota app_update esp_adc esp_driver_gpio esp_pm esp_timer json
                  mbedtls lwip mdns esp_driver_usb_serial_jtag
)
