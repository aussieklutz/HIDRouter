idf_component_register(
    SRCS
        "app_main.cpp"
        "ble_hid.cpp"
        "console.cpp"
        "indicator.cpp"
        "receivers.cpp"
        "router.cpp"
        "slot_store.cpp"
        "usb_input.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        bt
        dongle_radio
        driver
        esp_driver_gpio
        esp_driver_uart
        esp_timer
        json_writer
        nvs_flash
        router_core
        usb
)

# NimBLE's GATT tables are written with designated initializers that leave
# trailing members (cpfd, min_key_size, ...) zeroed on purpose.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)
