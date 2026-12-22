#pragma once

#include <cstdint>

#include "esp_err.h"
#include "router_core/dongle_link.hpp"
#include "router_core/hid_types.hpp"

// The receiver's USB device: what the target computer sees.
//
//   interface 0  HID boot keyboard (8-byte report, LED output) - works in BIOS/UEFI
//   interface 1  HID mouse (report ID 1, 16-bit X/Y, wheel, pan; boot mouse
//                when the host asks) + consumer control (report ID 2)
//   interface 2  HID vendor collection: provisioning feature reports (the
//                router binds the receiver through these when it is plugged
//                into the router's USB host port)
//   interface 3+4 CDC ACM: the JSON console (same protocol as the router)
namespace receiver::usb {

esp_err_t init(const char* serial);

// Each returns false when the endpoint is busy or the host is not ready;
// nothing is consumed then, so the caller simply tries again.
bool send_keyboard(const router::KeyboardState& keyboard);
bool send_mouse(const router::dongle::MouseOut& mouse);
bool send_consumer(uint16_t usage);
// 127 while the host uses the boot mouse protocol (BIOS), else 32767.
int32_t mouse_limit();

bool mounted();
bool suspended();
bool remote_wakeup_allowed();
uint8_t leds();
bool wake_host();

// Console transport: one JSON/log line to the CDC port (if open) and UART0.
void console_write_line(const char* line);

// Reboots into the ROM serial download mode on the native USB port, so the
// next flash needs no button presses.
[[noreturn]] void reboot_to_download_mode();

}  // namespace receiver::usb
