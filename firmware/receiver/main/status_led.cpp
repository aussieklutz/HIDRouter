#include "status_led.hpp"

#include <atomic>

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "nvs.h"
#include "receiver.hpp"
#include "router_core/slot_palette.hpp"

namespace receiver::status_led {

namespace palette = router::palette;

namespace {

constexpr gpio_num_t kLedGpio = GPIO_NUM_21;
constexpr gpio_num_t kButtonGpio = GPIO_NUM_0;
constexpr uint32_t kTickMs = 10;
constexpr uint32_t kUnbindHoldMs = 3000;
constexpr uint32_t kDimAfterMs = 30000;
constexpr const char* kNamespace = "hidrx";

struct Rgb {
    uint8_t r, g, b;
};

// Same colours as the router's slot indicator.
constexpr Rgb kOff = {0, 0, 0};
constexpr Rgb kWhite = {24, 24, 24};

led_strip_handle_t g_strip = nullptr;
std::atomic<bool> g_rgb{true};

Rgb dim(Rgb c) {
    return {static_cast<uint8_t>(c.r / 6), static_cast<uint8_t>(c.g / 6), static_cast<uint8_t>(c.b / 6)};
}

// What the LED is showing, apart from blink phase: dimming restarts when it changes.
uint32_t state_key(const View& v, bool holding) {
    return (holding ? 1u : 0u) | (v.bound ? 2u : 0u) | (v.router_online ? 4u : 0u) | (v.selected ? 8u : 0u) |
           (static_cast<uint32_t>(v.color) << 8) | (static_cast<uint32_t>(v.bound_at_ms) << 16);
}

Rgb compute(const View& v, uint32_t t_ms, bool holding) {
    if (holding) {
        return kWhite;
    }
    if (!v.bound || !palette::valid(v.color)) {
        return (t_ms % 2000) < 100 ? kWhite : kOff;
    }
    const palette::Rgb p = palette::rgb(v.color);
    const Rgb color = {p.r, p.g, p.b};
    if (v.bound_at_ms != 0 && t_ms - v.bound_at_ms < 900) {
        return ((t_ms - v.bound_at_ms) / 150) % 2 == 0 ? color : kOff;
    }
    if (!v.router_online) {
        return (t_ms % 1000) < 120 ? color : kOff;
    }
    return v.selected ? color : dim(color);
}

// 25 %, keeping a lit channel lit.
Rgb quarter(Rgb c) {
    auto q = [](uint8_t x) { return static_cast<uint8_t>(x == 0 ? 0 : (x + 3) / 4); };
    return {q(c.r), q(c.g), q(c.b)};
}

void task(void*) {
    Rgb shown = {1, 1, 1};
    uint32_t pressed_ms = 0;
    bool fired = false;
    uint32_t key = UINT32_MAX;
    uint32_t changed_ms = 0;
    for (;;) {
        const uint32_t t = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        const bool down = gpio_get_level(kButtonGpio) == 0;
        if (down) {
            pressed_ms += kTickMs;
            if (!fired && pressed_ms >= kUnbindHoldMs) {
                fired = true;
                post_button_long();
            }
        } else {
            pressed_ms = 0;
            fired = false;
        }
        const bool holding = down && pressed_ms >= 500 && !fired;
        const View v = view();
        const uint32_t k = state_key(v, holding);
        if (k != key) {
            key = k;
            changed_ms = t;
        }
        Rgb c = compute(v, t, holding);
        if (t - changed_ms >= kDimAfterMs) {
            c = quarter(c);  // power: nobody needs full brightness for a state that has not changed
        }
        if (g_strip != nullptr && (c.r != shown.r || c.g != shown.g || c.b != shown.b)) {
            // led_strip is configured as GRB; swap for boards wired RGB.
            if (g_rgb) {
                led_strip_set_pixel(g_strip, 0, c.g, c.r, c.b);
            } else {
                led_strip_set_pixel(g_strip, 0, c.r, c.g, c.b);
            }
            led_strip_refresh(g_strip);
            shown = c;
        }
        vTaskDelay(pdMS_TO_TICKS(kTickMs));
    }
}

}  // namespace

esp_err_t init() {
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) == ESP_OK) {
        uint8_t rgb = 1;
        if (nvs_get_u8(handle, "led_rgb", &rgb) == ESP_OK) {
            g_rgb = rgb != 0;
        }
        nvs_close(handle);
    }

    gpio_config_t button = {};
    button.pin_bit_mask = 1ULL << kButtonGpio;
    button.mode = GPIO_MODE_INPUT;
    button.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&button);

    led_strip_config_t strip_config = {};
    strip_config.strip_gpio_num = kLedGpio;
    strip_config.max_leds = 1;
    strip_config.led_model = LED_MODEL_WS2812;
    strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    led_strip_rmt_config_t rmt_config = {};
    rmt_config.resolution_hz = 10 * 1000 * 1000;
    if (led_strip_new_rmt_device(&strip_config, &rmt_config, &g_strip) == ESP_OK) {
        led_strip_clear(g_strip);
    } else {
        g_strip = nullptr;
    }
    return xTaskCreatePinnedToCore(&task, "status_led", 3072, nullptr, 2, nullptr, 0) == pdPASS ? ESP_OK
                                                                                                : ESP_ERR_NO_MEM;
}

void set_rgb_order(bool rgb) {
    g_rgb = rgb;
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_u8(handle, "led_rgb", rgb ? 1 : 0);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

}  // namespace receiver::status_led
