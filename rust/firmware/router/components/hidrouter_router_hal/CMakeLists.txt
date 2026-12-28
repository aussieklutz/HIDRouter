idf_component_register(
    SRCS
        "hidrouter_router_hal.cpp"
        "../../../../../firmware/router/main/usb_input.cpp"
        "../../../../../firmware/router/main/ble_hid.cpp"
        "../../../../../firmware/router/main/slot_store.cpp"
        "../../../../../firmware/router/main/indicator.cpp"
        "../../../../../firmware/router/main/console.cpp"
        "../../../../../firmware/router/main/receivers.cpp"
    INCLUDE_DIRS "include" "../../../../../firmware/router/main"
    REQUIRES
        bt
        dongle_radio
        driver
        esp_driver_gpio
        esp_driver_uart
        esp_timer
        esp_wifi
        json_writer
        nvs_flash
        router_core
        usb
        espressif__usb_host_hid
        espressif__led_strip
    PRIV_REQUIRES
        esp_netif
        esp_event
        mbedtls
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)
