#pragma once

#include <array>
#include <cstdint>

namespace router {

constexpr int kSlotCount = 6;
constexpr int kMaxKeys = 6;

namespace usage {
// Keyboard/Keypad page (0x07).
constexpr uint8_t kErrorRollOver = 0x01;
constexpr uint8_t kKey1 = 0x1E;
constexpr uint8_t kKey9 = 0x26;
constexpr uint8_t kKey0 = 0x27;
constexpr uint8_t kEnter = 0x28;
constexpr uint8_t kEscape = 0x29;
constexpr uint8_t kBackspace = 0x2A;
constexpr uint8_t kScrollLock = 0x47;
constexpr uint8_t kPause = 0x48;
constexpr uint8_t kKeypad1 = 0x59;
constexpr uint8_t kKeypad9 = 0x61;
constexpr uint8_t kKeypad0 = 0x62;
constexpr uint8_t kKeypadEnter = 0x58;
constexpr uint8_t kKeyboardPower = 0x66;
constexpr uint8_t kLeftControl = 0xE0;
constexpr uint8_t kRightGui = 0xE7;

// Consumer page (0x0C).
constexpr uint16_t kAcBack = 0x0224;
constexpr uint16_t kAcForward = 0x0225;
constexpr uint16_t kConsumerPower = 0x0030;
constexpr uint16_t kConsumerSleep = 0x0032;
}  // namespace usage

namespace page {
constexpr uint16_t kGenericDesktop = 0x01;
constexpr uint16_t kKeyboard = 0x07;
constexpr uint16_t kLed = 0x08;
constexpr uint16_t kButton = 0x09;
constexpr uint16_t kConsumer = 0x0C;
}  // namespace page

// Lock LED bits as used in a boot keyboard output report.
namespace led {
constexpr uint8_t kNumLock = 0x01;
constexpr uint8_t kCapsLock = 0x02;
constexpr uint8_t kScrollLock = 0x04;
}  // namespace led

struct KeyboardState {
    uint8_t modifiers = 0;
    std::array<uint8_t, kMaxKeys> keys = {};

    bool empty() const {
        if (modifiers != 0) {
            return false;
        }
        for (uint8_t key : keys) {
            if (key != 0) {
                return false;
            }
        }
        return true;
    }
    bool contains(uint8_t key) const {
        for (uint8_t k : keys) {
            if (k == key) {
                return true;
            }
        }
        return false;
    }
    bool operator==(const KeyboardState& other) const {
        return modifiers == other.modifiers && keys == other.keys;
    }
    bool operator!=(const KeyboardState& other) const { return !(*this == other); }
};

// Mouse buttons are bits 0..4 (left, right, middle, back, forward).
struct MouseSample {
    uint8_t buttons = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t wheel = 0;
    int32_t pan = 0;

    bool has_motion() const { return x != 0 || y != 0 || wheel != 0 || pan != 0; }
};

// Everything one USB input report can carry after descriptor decoding.
struct DecodedInput {
    bool has_keyboard = false;
    bool keyboard_rollover = false;
    KeyboardState keyboard;
    bool has_mouse = false;
    MouseSample mouse;
    bool has_consumer = false;
    uint16_t consumer = 0;
};

}  // namespace router
