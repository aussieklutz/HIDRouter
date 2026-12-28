idf_component_register(
    SRCS "hidrouter_hal.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        dongle_radio
        router_core
        espressif__esp_tinyusb
        espressif__led_strip
        esp_driver_gpio
        esp_driver_uart
        esp_driver_tsens
        esp_timer
        nvs_flash
        esp_wifi
    PRIV_REQUIRES
        esp_netif
        esp_event
        mbedtls
        soc
)
