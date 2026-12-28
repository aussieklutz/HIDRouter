#include "router_core/ble_report_map.hpp"

#include <algorithm>
#include <cstring>

namespace router::ble_hid {

// clang-format off
const uint8_t kReportMap[] = {
    // Keyboard, report ID 1
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,        //   Usage Minimum (Left Control)
    0x29, 0xE7,        //   Usage Maximum (Right GUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)   modifiers
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x01,        //   Input (Constant)                   reserved
    0x95, 0x05,        //   Report Count (5)
    0x75, 0x01,        //   Report Size (1)
    0x05, 0x08,        //   Usage Page (LEDs)
    0x19, 0x01,        //   Usage Minimum (Num Lock)
    0x29, 0x05,        //   Usage Maximum (Kana)
    0x91, 0x02,        //   Output (Data, Variable, Absolute)  lock LEDs
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x03,        //   Report Size (3)
    0x91, 0x01,        //   Output (Constant)                  padding
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x00,  //   Logical Maximum (255) - two bytes, "25 FF" would be -1
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x00,  //   Usage Maximum (255)
    0x81, 0x00,        //   Input (Data, Array)                 6 keys
    0xC0,              // End Collection

    // Mouse, report ID 2
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x02,        // Usage (Mouse)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x02,        //   Report ID (2)
    0x09, 0x01,        //   Usage (Pointer)
    0xA1, 0x00,        //   Collection (Physical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (1)
    0x29, 0x05,        //     Usage Maximum (5)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x95, 0x05,        //     Report Count (5)
    0x75, 0x01,        //     Report Size (1)
    0x81, 0x02,        //     Input (Data, Variable, Absolute)
    0x95, 0x01,        //     Report Count (1)
    0x75, 0x03,        //     Report Size (3)
    0x81, 0x01,        //     Input (Constant)
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x09, 0x31,        //     Usage (Y)
    0x16, 0x01, 0x80,  //     Logical Minimum (-32767)
    0x26, 0xFF, 0x7F,  //     Logical Maximum (32767)
    0x75, 0x10,        //     Report Size (16)
    0x95, 0x02,        //     Report Count (2)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x09, 0x38,        //     Usage (Wheel)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7F,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x05, 0x0C,        //     Usage Page (Consumer)
    0x0A, 0x38, 0x02,  //     Usage (AC Pan)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7F,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0xC0,              //   End Collection
    0xC0,              // End Collection

    // Consumer control, report ID 3
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x03,        //   Report ID (3)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x03,  //   Logical Maximum (1023)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x03,  //   Usage Maximum (1023)
    0x75, 0x10,        //   Report Size (16)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data, Array)
    0xC0,              // End Collection
};
// clang-format on
const size_t kReportMapSize = sizeof(kReportMap);

namespace {

int32_t clamp_take(int32_t* value, int32_t limit) {
    const int32_t taken = std::max(-limit, std::min(limit, *value));
    *value -= taken;
    return taken;
}

}  // namespace

void encode_keyboard(const KeyboardState& state, uint8_t out[kKeyboardInputSize]) {
    out[0] = state.modifiers;
    out[1] = 0;
    std::memcpy(&out[2], state.keys.data(), kMaxKeys);
}

MouseSample encode_mouse(const MouseSample& sample, uint8_t out[kMouseInputSize]) {
    MouseSample rest = sample;
    const int16_t x = static_cast<int16_t>(clamp_take(&rest.x, 32767));
    const int16_t y = static_cast<int16_t>(clamp_take(&rest.y, 32767));
    const int8_t wheel = static_cast<int8_t>(clamp_take(&rest.wheel, 127));
    const int8_t pan = static_cast<int8_t>(clamp_take(&rest.pan, 127));
    out[0] = static_cast<uint8_t>(sample.buttons & 0x1F);
    out[1] = static_cast<uint8_t>(x & 0xFF);
    out[2] = static_cast<uint8_t>((x >> 8) & 0xFF);
    out[3] = static_cast<uint8_t>(y & 0xFF);
    out[4] = static_cast<uint8_t>((y >> 8) & 0xFF);
    out[5] = static_cast<uint8_t>(wheel);
    out[6] = static_cast<uint8_t>(pan);
    return rest;
}

MouseSample encode_boot_mouse(const MouseSample& sample, uint8_t out[kBootMouseInputSize]) {
    MouseSample rest = sample;
    out[0] = static_cast<uint8_t>(sample.buttons & 0x07);
    out[1] = static_cast<uint8_t>(static_cast<int8_t>(clamp_take(&rest.x, 127)));
    out[2] = static_cast<uint8_t>(static_cast<int8_t>(clamp_take(&rest.y, 127)));
    rest.wheel = 0;
    rest.pan = 0;
    return rest;
}

void encode_consumer(uint16_t usage, uint8_t out[kConsumerInputSize]) {
    out[0] = static_cast<uint8_t>(usage & 0xFF);
    out[1] = static_cast<uint8_t>(usage >> 8);
}

}  // namespace router::ble_hid
