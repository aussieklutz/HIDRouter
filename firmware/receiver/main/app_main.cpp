#include <cstdio>

#include "dongle_radio.hpp"
#include "esp_log.h"
#include "nvs_flash.h"
#include "receiver.hpp"
#include "status_led.hpp"
#include "usb_device.hpp"

namespace {

constexpr const char* kTag = "app";

void check(esp_err_t err, const char* what) {
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "%s failed: %s", what, esp_err_to_name(err));
    }
}

}  // namespace

extern "C" void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(kTag, "NVS unusable (%s); erasing. The binding is lost.", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    check(err, "nvs init");

    // The receiver task (and its queue) must exist before USB callbacks post to it.
    check(receiver::start(), "receiver");
    uint8_t mac[6];
    dongle_radio::station_mac(mac);
    char serial[16];
    std::snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    check(receiver::usb::init(serial), "usb");
    check(receiver::status_led::init(), "status led");
}
