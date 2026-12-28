#pragma once

#include <cstddef>
#include <cstdint>

#include "router_core/hid_types.hpp"

// The BLE-side HID contract. The report map, the report IDs and the payload
// sizes below must agree; tests/host/test_ble_report_map.cpp parses the map with
// the same parser used for USB devices and checks every constant here.
namespace router::ble_hid {

constexpr uint8_t kKeyboardReportId = 1;
constexpr uint8_t kMouseReportId = 2;
constexpr uint8_t kConsumerReportId = 3;

constexpr size_t kKeyboardInputSize = 8;   // modifiers, reserved, 6 keys
constexpr size_t kKeyboardOutputSize = 1;  // lock LEDs
constexpr size_t kMouseInputSize = 7;      // buttons, X16, Y16, wheel, pan
constexpr size_t kConsumerInputSize = 2;   // one 16-bit consumer usage
constexpr size_t kBootKeyboardInputSize = 8;
constexpr size_t kBootMouseInputSize = 3;

// Bump whenever the GATT attribute layout changes. Bonded hosts cache handles;
// a mismatch with a slot's recorded version triggers a Service Changed indication.
constexpr uint16_t kGattLayoutVersion = 2;  // 2: serial service

extern const uint8_t kReportMap[];
extern const size_t kReportMapSize;

void encode_keyboard(const KeyboardState& state, uint8_t out[kKeyboardInputSize]);
// Encodes and clamps; returns the motion that did not fit so the caller can carry it.
MouseSample encode_mouse(const MouseSample& sample, uint8_t out[kMouseInputSize]);
MouseSample encode_boot_mouse(const MouseSample& sample, uint8_t out[kBootMouseInputSize]);
void encode_consumer(uint16_t usage, uint8_t out[kConsumerInputSize]);

}  // namespace router::ble_hid
