#include "ble_hid.hpp"
#include "console.hpp"
#include "esp_log.h"
#include "indicator.hpp"
#include "nvs_flash.h"
#include "router.hpp"
#include "slot_store.hpp"
#include "usb_input.hpp"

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
        // Losing NVS loses every bond; say so loudly.
        ESP_LOGE(kTag, "NVS unusable (%s); erasing. All slot bonds are lost.", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    check(err, "nvs init");

    // Order matters: the slot store must be loaded before the router task and
    // the BLE host read it, and the router queue must exist before anything
    // posts to it.
    check(router::slots::init(), "slot store");
    check(router::start(), "router start");
    check(router::console::init(), "console");
    check(router::indicator::init(), "indicator");
    check(router::ble::init(), "ble");
    check(router::usb::init(), "usb");
}
