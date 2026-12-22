idf_component_register(
    SRCS
        "app_main.cpp"
        "receiver.cpp"
        "status_led.cpp"
        "usb_device.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        dongle_radio
        esp_driver_gpio
        esp_driver_tsens
        esp_driver_uart
        esp_timer
        json_writer
        nvs_flash
        router_core
)
