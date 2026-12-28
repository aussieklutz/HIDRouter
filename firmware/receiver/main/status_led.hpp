#pragma once

#include "esp_err.h"

// The Waveshare ESP32-S3-Zero's WS2812 (GPIO21) and BOOT button (GPIO0).
//
// LED: white blink = not bound; slot colour blinking = bound, router silent;
// slot colour dim = router heard, another slot active; slot colour bright =
// this computer is the active one. Three quick flashes confirm a new binding.
// Button: hold 3 s to forget the binding.
namespace receiver::status_led {

esp_err_t init();
// Some board batches wire the LED as RGB instead of GRB. Persisted.
void set_rgb_order(bool rgb);

}  // namespace receiver::status_led
