# ESP-NOW transport and AES-CCM framing shared by the router and the receiver.
idf_component_register(
    SRCS "dongle_radio.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_event esp_netif esp_wifi mbedtls nvs_flash router_core
)
