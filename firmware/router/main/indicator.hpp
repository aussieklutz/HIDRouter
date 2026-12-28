#pragma once

#include <cstdint>

#include "esp_err.h"

// WS2812 status LED (GPIO48) and the IO0 user button.
//
// LED language: the slot's colour, flashed once per slot number (S3 = three
// flashes) then a pause.
//   connected            solid slot colour
//   reconnect advertising flash count, normal brightness
//   unpaired, idle        flash count, dim, long pause
//   pairing               fast blink in slot colour
//   passkey entry         slot colour alternating with white
//   switching             flash count of the target slot, quick
//   button held long      solid white (release now to clear/pair)
//   error                 red triple blink for about a second
namespace router::indicator {

enum class Mode : uint8_t { kOff, kIdleUnpaired, kAdvertising, kPairing, kPasskey, kConnected, kSwitching };

struct View {
    Mode mode = Mode::kOff;
    int slot = 0;
};

esp_err_t init();
void set_view(const View& view);
void flash_error();

}  // namespace router::indicator
