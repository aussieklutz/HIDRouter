#pragma once

#include <cstdint>
#include <cstring>

#include "router_core/hid_types.hpp"

// The eight slot colours. A slot's colour names it (HIDRTR_<COLOUR>_<N>) and
// lights the router's and its receiver's LED. Each colour is used by at most
// one slot; the colour belongs to the slot number, so swapping slots leaves
// colours in place and moves the hosts.
namespace router::palette {

struct Rgb {
    uint8_t r, g, b;
};

constexpr int kCount = 8;
constexpr uint8_t kNone = 0xFF;

constexpr const char* kNames[kCount] = {"red", "green", "blue", "white", "cyan", "orange", "purple", "magenta"};
constexpr const char* kUpperNames[kCount] = {"RED", "GREEN", "BLUE", "WHITE", "CYAN", "ORANGE", "PURPLE", "MAGENTA"};

// LED levels, kept low: a WS2812 at full drive is blinding and warm.
constexpr Rgb kColors[kCount] = {
    {40, 0, 0}, {0, 40, 0}, {0, 0, 48}, {28, 28, 28}, {0, 32, 32}, {44, 14, 0}, {18, 0, 44}, {36, 0, 36},
};

// Slots 1-6 start as red, green, blue, white, cyan, orange.
constexpr uint8_t kDefaults[kSlotCount] = {0, 1, 2, 3, 4, 5};

inline bool valid(uint8_t index) {
    return index < kCount;
}

inline Rgb rgb(uint8_t index) {
    return valid(index) ? kColors[index] : Rgb{8, 8, 8};
}

// Accepts any case. Returns kNone when unknown.
inline uint8_t find(const char* name) {
    if (name == nullptr) {
        return kNone;
    }
    for (int i = 0; i < kCount; ++i) {
        const char* a = name;
        const char* b = kNames[i];
        while (*a != '\0' && *b != '\0' && (*a | 0x20) == *b) {
            ++a;
            ++b;
        }
        if (*a == '\0' && *b == '\0') {
            return static_cast<uint8_t>(i);
        }
    }
    return kNone;
}

}  // namespace router::palette
