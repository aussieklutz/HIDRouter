idf_component_register(
    SRCS "harness.c"
    INCLUDE_DIRS "."
    REQUIRES bt esp_hid esp_driver_uart esp_timer nvs_flash
)
