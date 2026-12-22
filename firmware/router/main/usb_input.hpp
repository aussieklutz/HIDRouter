#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "router_core/dongle_protocol.hpp"

// USB HID host. Every HID interface (directly attached or behind a hub) is an
// independent source with its own parsed report descriptor. Input reports are
// decoded here and posted to the router task.
//
// Keyboard LED output runs in a separate worker task: a control transfer that
// times out on a stubborn device never delays input.
//
// A HID Router receiver plugged in here is not an input device: its keyboard
// and mouse interfaces are ignored, and its provisioning interface is reported
// to the router (MsgType::kReceiverAttached) so it can be given a slot key.
namespace router::usb {

esp_err_t init();

// Latest-value-wins; sent asynchronously to every interface whose descriptor
// declares an LED output report.
void set_leds(uint8_t boot_leds);

struct InterfaceInfo {
    uint8_t source = 0;
    uint8_t device_address = 0;
    uint8_t interface = 0;
    uint16_t vid = 0;
    uint16_t pid = 0;
    bool keyboard = false;
    bool mouse = false;
    bool consumer = false;
    bool led_output = false;
    bool boot_protocol = false;
    bool receiver = false;  // a HID Router receiver's interface (not an input)
    uint32_t reports = 0;
    uint32_t undecoded = 0;
    uint32_t transfer_errors = 0;
    uint32_t led_writes = 0;
    uint32_t led_failures = 0;
};

size_t list(InterfaceInfo* out, size_t capacity);

// Writes the key to the receiver on `source` and reads its identity back.
// Runs on the worker task; the outcome arrives as MsgType::kReceiverBindResult.
esp_err_t bind_receiver(uint8_t source, const dongle::BindRequest& request);
bool hub_support();

}  // namespace router::usb
