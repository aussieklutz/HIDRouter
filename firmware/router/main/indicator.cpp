#include "indicator.hpp"

#include <atomic>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "router.hpp"
#include "router_core/slot_palette.hpp"
#include "slot_store.hpp"

namespace router::indicator {

namespace {

constexpr const char* kTag = "indicator";
constexpr gpio_num_t kLedGpio = GPIO_NUM_48;
constexpr gpio_num_t kButtonGpio = GPIO_NUM_0;
constexpr uint32_t kTickMs = 10;
constexpr uint32_t kDebounceMs = 30;
constexpr uint32_t kLongPressMs = 1500;

struct Rgb {
    uint8_t r, g, b;
};

constexpr Rgb kOff = {0, 0, 0};
constexpr Rgb kWhite = {32, 32, 32};
constexpr Rgb kRed = {60, 0, 0};

led_strip_handle_t g_strip = nullptr;
std::atomic<uint32_t> g_view{0};  // mode << 8 | slot
std::atomic<int64_t> g_error_until_us{0};
bool g_long_armed = false;

Rgb dim(Rgb c) {
    return {static_cast<uint8_t>(c.r / 6), static_cast<uint8_t>(c.g / 6), static_cast<uint8_t>(c.b / 6)};
}

// 25 %, keeping a lit channel lit.
Rgb quarter(Rgb c) {
    auto q = [](uint8_t x) { return static_cast<uint8_t>(x == 0 ? 0 : (x + 3) / 4); };
    return {q(c.r), q(c.g), q(c.b)};
}

constexpr uint32_t kDimAfterMs = 30000;

// N flashes of `on_ms`/`off_ms`, then `pause_ms` dark.
bool flash_count(uint32_t t_ms, int count, uint32_t on_ms, uint32_t off_ms, uint32_t pause_ms) {
    const uint32_t period = static_cast<uint32_t>(count) * (on_ms + off_ms) + pause_ms;
    const uint32_t phase = t_ms % period;
    if (phase >= static_cast<uint32_t>(count) * (on_ms + off_ms)) {
        return false;
    }
    return (phase % (on_ms + off_ms)) < on_ms;
}

Rgb compute(uint32_t t_ms) {
    if (g_long_armed) {
        return kWhite;
    }
    if (esp_timer_get_time() < g_error_until_us.load()) {
        return ((t_ms / 120) % 2) == 0 ? kRed : kOff;
    }
    const uint32_t view = g_view.load();
    const auto mode = static_cast<Mode>(view >> 8);
    const int slot = static_cast<int>(view & 0xFF) % 6;
    const palette::Rgb c = palette::rgb(slots::color_index(slot));
    const Rgb color = {c.r, c.g, c.b};
    const int count = slot + 1;
    switch (mode) {
        case Mode::kOff:
            return kOff;
        case Mode::kConnected:
            return dim(color);
        case Mode::kAdvertising:
            return flash_count(t_ms, count, 150, 200, 1000) ? color : kOff;
        case Mode::kIdleUnpaired:
            return flash_count(t_ms, count, 150, 200, 2000) ? dim(color) : kOff;
        case Mode::kPairing:
            return ((t_ms / 100) % 2) == 0 ? color : kOff;
        case Mode::kPasskey:
            return ((t_ms / 250) % 2) == 0 ? color : kWhite;
        case Mode::kSwitching:
            return flash_count(t_ms, count, 80, 120, 400) ? color : kOff;
    }
    return kOff;
}

void task(void*) {
    Rgb shown = {1, 1, 1};
    bool pressed = false;
    uint32_t pressed_ms = 0;
    uint32_t stable_ms = 0;
    bool raw_last = false;
    uint32_t t_ms = 0;
    uint64_t key = UINT64_MAX;  // what the LED shows, apart from blink phase
    uint32_t changed_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kTickMs));
        t_ms += kTickMs;

        // Button: active low, debounced.
        const bool raw = gpio_get_level(kButtonGpio) == 0;
        if (raw != raw_last) {
            raw_last = raw;
            stable_ms = 0;
        } else if (stable_ms < kDebounceMs) {
            stable_ms += kTickMs;
            if (stable_ms >= kDebounceMs && raw != pressed) {
                pressed = raw;
                if (pressed) {
                    pressed_ms = 0;
                } else {
                    post_button(g_long_armed ? ButtonGesture::kLong : ButtonGesture::kShort);
                    g_long_armed = false;
                }
            }
        }
        if (pressed) {
            pressed_ms += kTickMs;
            if (!g_long_armed && pressed_ms >= kLongPressMs) {
                g_long_armed = true;
                post_button(ButtonGesture::kLongArmed);
            }
        }

        if (g_strip == nullptr) {
            continue;
        }
        Rgb next = compute(t_ms);
        // Full brightness while something changes; a quarter once it has
        // been the same for 30 s.
        const uint64_t k = (static_cast<uint64_t>(g_view.load()) << 16) |
                           (static_cast<uint64_t>(slots::color_index(static_cast<int>(g_view.load() & 0xFF) % 6)) << 8) |
                           (g_long_armed ? 1u : 0u) | (esp_timer_get_time() < g_error_until_us.load() ? 2u : 0u);
        if (k != key) {
            key = k;
            changed_ms = t_ms;
        }
        if (t_ms - changed_ms >= kDimAfterMs) {
            next = quarter(next);
        }
        if (next.r != shown.r || next.g != shown.g || next.b != shown.b) {
            shown = next;
            led_strip_set_pixel(g_strip, 0, shown.r, shown.g, shown.b);
            led_strip_refresh(g_strip);
        }
    }
}

}  // namespace

esp_err_t init() {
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
    rmt_config.clk_src = RMT_CLK_SRC_DEFAULT;
    rmt_config.resolution_hz = 10 * 1000 * 1000;
    if (led_strip_new_rmt_device(&strip_config, &rmt_config, &g_strip) != ESP_OK) {
        ESP_LOGW(kTag, "WS2812 init failed; running without status LED");
        g_strip = nullptr;
    } else {
        led_strip_clear(g_strip);
    }
    return xTaskCreatePinnedToCore(&task, "indicator", 3072, nullptr, 2, nullptr, 1) == pdPASS ? ESP_OK
                                                                                               : ESP_ERR_NO_MEM;
}

void set_view(const View& view) {
    g_view.store((static_cast<uint32_t>(view.mode) << 8) | static_cast<uint32_t>(view.slot & 0xFF));
}

void flash_error() {
    g_error_until_us.store(esp_timer_get_time() + 1000 * 1000);
}

}  // namespace router::indicator
