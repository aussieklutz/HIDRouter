#pragma once

#include <array>
#include <bitset>
#include <cstdint>

#include "router_core/hid_types.hpp"

namespace router {

// What to do with mouse buttons 4 and 5.
enum class ExtraButtonMode : uint8_t {
    kConsumer,  // AC Back / AC Forward consumer usages (default)
    kMouse,     // pass through as mouse buttons 4 and 5
};

enum class ControlAction : uint8_t {
    kNone,
    kNextSlot,
    kSelectSlot,
    kPreviousSlot,  // back to the slot that was active before this one
    kPairOrClear,   // like the router button's long press, on the active slot
    kHotkeysOff,    // bypass started: control keys reach the host for kBypassMs
    kHotkeysOn,     // bypass ended
};

// What a hotkey gesture does (configurable per gesture).
enum class HotkeyAction : uint8_t { kNone, kPreviousSlot, kNextSlot, kBypass, kPairOrClear };

const char* hotkey_action_name(HotkeyAction action);
bool parse_hotkey_action(const char* name, HotkeyAction* out);

// Scroll Lock (and/or Pause) gestures. A tap waits kDoubleTapMs for a second
// tap unless double_tap does nothing.
struct HotkeyConfig {
    HotkeyAction tap = HotkeyAction::kPreviousSlot;
    HotkeyAction double_tap = HotkeyAction::kNextSlot;
    HotkeyAction hold = HotkeyAction::kBypass;
    bool digit_select = true;  // hotkey held + 1-6 selects that slot
    bool scroll_lock = true;   // Scroll Lock is a hotkey
    bool pause = true;         // Pause is a hotkey (make/break arrive together on many keyboards: taps only)

    bool operator==(const HotkeyConfig&) const = default;
};

struct ControlEvent {
    ControlAction action = ControlAction::kNone;
    int slot = -1;  // 0-based, for kSelectSlot
};

enum class PasskeyAction : uint8_t { kNone, kEdited, kSubmit, kCancel };

struct PasskeyEvent {
    PasskeyAction action = PasskeyAction::kNone;
    uint8_t digits = 0;     // digits currently typed
    uint32_t value = 0;     // for kSubmit
};

// Result of feeding one input into the pipeline.
struct PipelineOutput {
    bool keyboard_changed = false;
    KeyboardState keyboard;
    bool mouse_changed = false;  // buttons changed or motion present
    MouseSample mouse;           // forwarded buttons + this input's motion
    bool consumer_changed = false;
    uint16_t consumer = 0;
    ControlEvent control;
    PasskeyEvent passkey;
};

// Merges every USB/injected source into one forwarded HID state and applies
// the router's policy: control-key consumption, blocked usages, key masking
// after a context switch, passkey capture and extra mouse buttons.
//
// Hotkey gestures (HotkeyConfig): tap, double tap, hold (kHoldMs) and hotkey +
// digit. The bypass action lets the hotkeys themselves through to the host for
// kBypassMs, for when the hotkeys are in the way.
//
// Not thread-safe; owned by the router task.
class InputPipeline {
public:
    static constexpr int kMaxSources = 16;
    static constexpr uint8_t kInjectedSource = kMaxSources - 1;
    static constexpr uint32_t kDoubleTapMs = 300;  // release to the next press
    static constexpr uint32_t kHoldMs = 1000;
    static constexpr uint32_t kBypassMs = 30000;

    void set_extra_button_mode(ExtraButtonMode mode) { extra_button_mode_ = mode; }
    ExtraButtonMode extra_button_mode() const { return extra_button_mode_; }

    void set_hotkeys(const HotkeyConfig& config);
    const HotkeyConfig& hotkeys() const { return hotkeys_; }

    void on_input(uint8_t source, const DecodedInput& input, uint32_t now_ms, PipelineOutput* out);
    void on_input(uint8_t source, const DecodedInput& input, PipelineOutput* out) {
        on_input(source, input, now_ms_, out);
    }
    void on_source_removed(uint8_t source, PipelineOutput* out);
    // Fires a held hotkey, a tap whose double-tap window passed, and the end of
    // a bypass.
    void tick(uint32_t now_ms, PipelineOutput* out);
    // Milliseconds until tick() has something to do (UINT32_MAX: nothing).
    uint32_t next_deadline_ms(uint32_t now_ms) const;
    bool hotkeys_bypassed() const { return bypass_; }
    uint32_t bypass_remaining_ms(uint32_t now_ms) const;

    // Called when the active slot changes: everything currently held is masked
    // until physically released, and the forwarded state drops to empty.
    void mask_held_inputs(PipelineOutput* out);

    void set_passkey_capture(bool enabled);
    bool passkey_capture() const { return passkey_capture_; }
    uint8_t passkey_digits() const { return passkey_length_; }

    const KeyboardState& forwarded_keyboard() const { return forwarded_keyboard_; }
    uint8_t forwarded_buttons() const { return forwarded_buttons_; }
    uint16_t forwarded_consumer() const { return forwarded_consumer_; }

private:
    struct Source {
        bool active = false;
        KeyboardState keyboard;
        uint8_t buttons = 0;
        uint16_t consumer = 0;
    };

    void recompute(PipelineOutput* out, const MouseSample* motion);
    bool merge_keyboard(KeyboardState* merged) const;
    void run_control_policy(const KeyboardState& merged, PipelineOutput* out);
    void fire(HotkeyAction action, const KeyboardState& merged, PipelineOutput* out);
    bool is_control_key(uint8_t key) const;
    bool control_down(const KeyboardState& state) const;
    void run_passkey_capture(const KeyboardState& merged, PipelineOutput* out);

    static bool is_blocked_key(uint8_t key);
    static bool is_blocked_consumer(uint16_t usage);

    std::array<Source, kMaxSources> sources_ = {};
    ExtraButtonMode extra_button_mode_ = ExtraButtonMode::kConsumer;

    KeyboardState previous_merged_;

    HotkeyConfig hotkeys_;
    uint32_t now_ms_ = 0;

    // Hotkey gesture state.
    bool chord_active_ = false;
    bool chord_used_ = false;      // another key went down while it was held
    bool hold_fired_ = false;
    bool second_press_ = false;    // this press followed a tap within kDoubleTapMs
    uint32_t press_ms_ = 0;
    bool tap_pending_ = false;     // a tap waiting out the double-tap window
    uint32_t tap_released_ms_ = 0;
    bool bypass_ = false;
    uint32_t bypass_until_ms_ = 0;
    std::bitset<256> consumed_keys_;  // chord keys, stripped until released

    // Context-switch masks.
    std::bitset<256> masked_keys_;
    uint8_t masked_modifiers_ = 0;
    uint8_t masked_buttons_ = 0;
    uint16_t masked_consumer_ = 0;

    // Passkey capture.
    bool passkey_capture_ = false;
    std::array<uint8_t, 6> passkey_digits_ = {};
    uint8_t passkey_length_ = 0;

    KeyboardState forwarded_keyboard_;
    uint8_t forwarded_buttons_ = 0;
    uint16_t forwarded_consumer_ = 0;
};

}  // namespace router
