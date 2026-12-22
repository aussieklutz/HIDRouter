#pragma once

#include <cstdint>

#include "esp_err.h"
#include "router_core/dongle_protocol.hpp"

// The receiver task owns the binding, the link state and the USB output.
// USB callbacks, the radio and the button only post to it.
namespace receiver {

esp_err_t start();

enum class Wake : uint8_t { kUsbState, kUsbReady };
// Non-blocking; safe from the TinyUSB task.
void notify(Wake wake);
void post_command(const char* line);
void post_bind(const router::dongle::BindRequest& request, const char* via);
void post_unbind(const char* via);
void post_button_long();

// For the provisioning GET_REPORT, answered from the TinyUSB task.
router::dongle::Identity identity();

struct View {
    bool bound = false;
    int slot = -1;
    uint8_t color = 0xFF;  // router_core/slot_palette.hpp index
    bool router_online = false;
    bool selected = false;
    uint32_t bound_at_ms = 0;  // for a short confirmation flash
};
View view();

}  // namespace receiver
