#include "router_core/input_pipeline.hpp"

#include <cstring>

namespace router {

namespace {

// Returns 1..9 / 0 for digit usages (top row or keypad), -1 otherwise.
int digit_value(uint8_t key) {
    if (key >= usage::kKey1 && key <= usage::kKey9) {
        return key - usage::kKey1 + 1;
    }
    if (key == usage::kKey0 || key == usage::kKeypad0) {
        return 0;
    }
    if (key >= usage::kKeypad1 && key <= usage::kKeypad9) {
        return key - usage::kKeypad1 + 1;
    }
    return -1;
}

bool newly_pressed(const KeyboardState& now, const KeyboardState& before, uint8_t key) {
    return key != 0 && now.contains(key) && !before.contains(key);
}

bool reached(uint32_t now_ms, uint32_t deadline_ms) {
    return static_cast<int32_t>(now_ms - deadline_ms) >= 0;
}

}  // namespace

const char* hotkey_action_name(HotkeyAction action) {
    switch (action) {
        case HotkeyAction::kPreviousSlot:
            return "previous";
        case HotkeyAction::kNextSlot:
            return "next";
        case HotkeyAction::kBypass:
            return "bypass";
        case HotkeyAction::kPairOrClear:
            return "pair_clear";
        case HotkeyAction::kNone:
            break;
    }
    return "none";
}

bool parse_hotkey_action(const char* name, HotkeyAction* out) {
    for (HotkeyAction a : {HotkeyAction::kNone, HotkeyAction::kPreviousSlot, HotkeyAction::kNextSlot,
                           HotkeyAction::kBypass, HotkeyAction::kPairOrClear}) {
        if (std::strcmp(name, hotkey_action_name(a)) == 0) {
            *out = a;
            return true;
        }
    }
    return false;
}

void InputPipeline::set_hotkeys(const HotkeyConfig& config) {
    hotkeys_ = config;
    tap_pending_ = false;
}

bool InputPipeline::is_control_key(uint8_t key) const {
    return (key == usage::kScrollLock && hotkeys_.scroll_lock) || (key == usage::kPause && hotkeys_.pause);
}

bool InputPipeline::control_down(const KeyboardState& state) const {
    return (hotkeys_.scroll_lock && state.contains(usage::kScrollLock)) ||
           (hotkeys_.pause && state.contains(usage::kPause));
}

bool InputPipeline::is_blocked_key(uint8_t key) {
    return key == usage::kKeyboardPower;
}

bool InputPipeline::is_blocked_consumer(uint16_t usage) {
    return usage == usage::kConsumerPower || usage == usage::kConsumerSleep;
}

void InputPipeline::on_input(uint8_t source, const DecodedInput& input, uint32_t now_ms, PipelineOutput* out) {
    *out = PipelineOutput{};
    now_ms_ = now_ms;
    if (source >= kMaxSources) {
        return;
    }
    Source& src = sources_[source];
    src.active = true;
    // A rollover/error report carries no usable key state: keep the previous one.
    if (input.has_keyboard && !input.keyboard_rollover) {
        src.keyboard = input.keyboard;
    }
    if (input.has_mouse) {
        src.buttons = static_cast<uint8_t>(input.mouse.buttons & 0x1F);
    }
    if (input.has_consumer) {
        src.consumer = input.consumer;
    }
    MouseSample motion;
    if (input.has_mouse) {
        motion = input.mouse;
    }
    recompute(out, input.has_mouse ? &motion : nullptr);
}

void InputPipeline::on_source_removed(uint8_t source, PipelineOutput* out) {
    *out = PipelineOutput{};
    if (source >= kMaxSources) {
        return;
    }
    sources_[source] = Source{};
    recompute(out, nullptr);
}

void InputPipeline::mask_held_inputs(PipelineOutput* out) {
    *out = PipelineOutput{};
    KeyboardState merged;
    if (!merge_keyboard(&merged)) {
        merged = previous_merged_;
    }
    for (uint8_t key : merged.keys) {
        if (key != 0) {
            masked_keys_.set(key);
        }
    }
    masked_modifiers_ |= merged.modifiers;
    uint8_t buttons = 0;
    for (const auto& src : sources_) {
        buttons |= src.buttons;
    }
    masked_buttons_ |= buttons;
    masked_consumer_ = 0;
    for (const auto& src : sources_) {
        if (src.consumer != 0) {
            masked_consumer_ = src.consumer;
            break;
        }
    }
    recompute(out, nullptr);
}

void InputPipeline::set_passkey_capture(bool enabled) {
    if (passkey_capture_ && !enabled) {
        // Keys still held when capture ends (typically Enter) must not leak
        // to the host as fresh presses.
        for (uint8_t key : previous_merged_.keys) {
            if (key != 0) {
                masked_keys_.set(key);
            }
        }
        masked_modifiers_ |= previous_merged_.modifiers;
    }
    passkey_capture_ = enabled;
    passkey_digits_.fill(0);
    passkey_length_ = 0;
}

bool InputPipeline::merge_keyboard(KeyboardState* merged) const {
    *merged = KeyboardState{};
    int count = 0;
    for (const auto& src : sources_) {
        if (!src.active) {
            continue;
        }
        merged->modifiers |= src.keyboard.modifiers;
        for (uint8_t key : src.keyboard.keys) {
            if (key == 0 || merged->contains(key)) {
                continue;
            }
            if (count >= kMaxKeys) {
                return false;
            }
            merged->keys[static_cast<size_t>(count++)] = key;
        }
    }
    return true;
}

void InputPipeline::fire(HotkeyAction action, const KeyboardState& merged, PipelineOutput* out) {
    switch (action) {
        case HotkeyAction::kNone:
            return;
        case HotkeyAction::kPreviousSlot:
            out->control = ControlEvent{ControlAction::kPreviousSlot, -1};
            return;
        case HotkeyAction::kNextSlot:
            out->control = ControlEvent{ControlAction::kNextSlot, -1};
            return;
        case HotkeyAction::kPairOrClear:
            out->control = ControlEvent{ControlAction::kPairOrClear, -1};
            return;
        case HotkeyAction::kBypass:
            bypass_ = true;
            bypass_until_ms_ = now_ms_ + kBypassMs;
            tap_pending_ = false;
            // The key that started it stays the router's until released, so the
            // host does not see a stray Scroll Lock press.
            for (uint8_t key : merged.keys) {
                if (is_control_key(key)) {
                    consumed_keys_.set(key);
                }
            }
            out->control = ControlEvent{ControlAction::kHotkeysOff, -1};
            return;
    }
}

void InputPipeline::tick(uint32_t now_ms, PipelineOutput* out) {
    *out = PipelineOutput{};
    now_ms_ = now_ms;
    if (chord_active_ && !chord_used_ && !hold_fired_ && hotkeys_.hold != HotkeyAction::kNone &&
        reached(now_ms, press_ms_ + kHoldMs)) {
        hold_fired_ = true;
        second_press_ = false;
        fire(hotkeys_.hold, previous_merged_, out);
    } else if (tap_pending_ && reached(now_ms, tap_released_ms_ + kDoubleTapMs)) {
        tap_pending_ = false;
        fire(hotkeys_.tap, previous_merged_, out);
    } else if (bypass_ && reached(now_ms, bypass_until_ms_)) {
        bypass_ = false;
        // A hotkey still held stops being forwarded: the host sees it released.
        recompute(out, nullptr);
        out->control = ControlEvent{ControlAction::kHotkeysOn, -1};
    }
}

uint32_t InputPipeline::next_deadline_ms(uint32_t now_ms) const {
    uint32_t wait = UINT32_MAX;
    auto consider = [&](uint32_t deadline) {
        const int32_t delta = static_cast<int32_t>(deadline - now_ms);
        const uint32_t until = delta <= 0 ? 0u : static_cast<uint32_t>(delta);
        wait = until < wait ? until : wait;
    };
    if (chord_active_ && !chord_used_ && !hold_fired_ && hotkeys_.hold != HotkeyAction::kNone) {
        consider(press_ms_ + kHoldMs);
    }
    if (tap_pending_) {
        consider(tap_released_ms_ + kDoubleTapMs);
    }
    if (bypass_) {
        consider(bypass_until_ms_);
    }
    return wait;
}

uint32_t InputPipeline::bypass_remaining_ms(uint32_t now_ms) const {
    if (!bypass_ || reached(now_ms, bypass_until_ms_)) {
        return 0;
    }
    return bypass_until_ms_ - now_ms;
}

void InputPipeline::run_control_policy(const KeyboardState& merged, PipelineOutput* out) {
    if (bypass_) {
        return;  // hotkeys off: everything reaches the host until tick() ends it
    }
    const bool chord_down = control_down(merged);
    const bool chord_was_down = control_down(previous_merged_);

    if (chord_down && !chord_was_down) {
        chord_active_ = true;
        chord_used_ = false;
        hold_fired_ = false;
        press_ms_ = now_ms_;
        second_press_ = tap_pending_ && !reached(now_ms_, tap_released_ms_ + kDoubleTapMs);
        if (tap_pending_ && !second_press_) {
            fire(hotkeys_.tap, merged, out);  // tick() was late: the tap still counts
        }
        tap_pending_ = false;
    }

    if (chord_active_ && chord_down) {
        for (uint8_t key : merged.keys) {
            if (!newly_pressed(merged, previous_merged_, key) || is_control_key(key)) {
                continue;
            }
            // Anything pressed with the hotkey held makes it a chord, not a tap.
            chord_used_ = true;
            second_press_ = false;
            if (!hotkeys_.digit_select) {
                continue;  // chords off: the key reaches the host
            }
            consumed_keys_.set(key);
            const int digit = digit_value(key);
            if (digit >= 1 && digit <= kSlotCount) {
                out->control = ControlEvent{ControlAction::kSelectSlot, digit - 1};
            }
        }
    }

    if (chord_active_ && !chord_down) {
        const bool long_press = reached(now_ms_, press_ms_ + kHoldMs);
        if (!chord_used_ && !hold_fired_ && !long_press) {
            if (second_press_) {
                fire(hotkeys_.double_tap, merged, out);
            } else if (hotkeys_.double_tap == HotkeyAction::kNone) {
                fire(hotkeys_.tap, merged, out);  // nothing to wait for
            } else {
                tap_pending_ = true;
                tap_released_ms_ = now_ms_;
            }
        }
        chord_active_ = false;
        chord_used_ = false;
        hold_fired_ = false;
        second_press_ = false;
    }
}

void InputPipeline::run_passkey_capture(const KeyboardState& merged, PipelineOutput* out) {
    for (uint8_t key : merged.keys) {
        if (!newly_pressed(merged, previous_merged_, key) || consumed_keys_.test(key)) {
            continue;
        }
        const int digit = digit_value(key);
        if (digit >= 0) {
            if (passkey_length_ < passkey_digits_.size()) {
                passkey_digits_[passkey_length_++] = static_cast<uint8_t>(digit);
            }
            out->passkey = PasskeyEvent{PasskeyAction::kEdited, passkey_length_, 0};
        } else if (key == usage::kBackspace) {
            if (passkey_length_ > 0) {
                --passkey_length_;
            }
            out->passkey = PasskeyEvent{PasskeyAction::kEdited, passkey_length_, 0};
        } else if (key == usage::kEscape) {
            passkey_length_ = 0;
            out->passkey = PasskeyEvent{PasskeyAction::kCancel, 0, 0};
            return;
        } else if (key == usage::kEnter || key == usage::kKeypadEnter) {
            if (passkey_length_ == passkey_digits_.size()) {
                uint32_t value = 0;
                for (uint8_t d : passkey_digits_) {
                    value = value * 10 + d;
                }
                passkey_length_ = 0;
                out->passkey = PasskeyEvent{PasskeyAction::kSubmit, 6, value};
                return;
            }
            // A partial code is never submitted.
        }
    }
}

void InputPipeline::recompute(PipelineOutput* out, const MouseSample* motion) {
    KeyboardState merged;
    if (!merge_keyboard(&merged)) {
        // More than six keys across all sources: hold the previous state, as a
        // host does for ErrorRollOver.
        merged = previous_merged_;
    }

    for (size_t key = 0; key < 256; ++key) {
        if (!merged.contains(static_cast<uint8_t>(key))) {
            consumed_keys_.reset(key);
            masked_keys_.reset(key);
        }
    }
    masked_modifiers_ &= merged.modifiers;

    run_control_policy(merged, out);
    if (passkey_capture_) {
        run_passkey_capture(merged, out);
    }

    KeyboardState forwarded;
    if (!passkey_capture_) {
        forwarded.modifiers = static_cast<uint8_t>(merged.modifiers & ~masked_modifiers_);
        size_t index = 0;
        for (uint8_t key : merged.keys) {
            const bool control = is_control_key(key) && !bypass_;
            if (key == 0 || control || is_blocked_key(key) || consumed_keys_.test(key) || masked_keys_.test(key)) {
                continue;
            }
            forwarded.keys[index++] = key;
        }
    }
    previous_merged_ = merged;
    if (forwarded != forwarded_keyboard_) {
        forwarded_keyboard_ = forwarded;
        out->keyboard_changed = true;
    }
    out->keyboard = forwarded_keyboard_;

    uint8_t merged_buttons = 0;
    uint16_t source_consumer = 0;
    for (const auto& src : sources_) {
        merged_buttons |= src.buttons;
        if (source_consumer == 0 && src.consumer != 0 && !is_blocked_consumer(src.consumer)) {
            source_consumer = src.consumer;
        }
    }
    masked_buttons_ &= merged_buttons;
    if (masked_consumer_ != 0 && source_consumer != masked_consumer_) {
        masked_consumer_ = 0;
    }
    if (source_consumer == masked_consumer_) {
        source_consumer = 0;
    }

    uint8_t live_buttons = static_cast<uint8_t>(merged_buttons & ~masked_buttons_);
    uint16_t extra_consumer = 0;
    if (extra_button_mode_ == ExtraButtonMode::kConsumer) {
        if (live_buttons & 0x08) {
            extra_consumer = usage::kAcBack;
        } else if (live_buttons & 0x10) {
            extra_consumer = usage::kAcForward;
        }
        live_buttons &= 0x07;
    }

    const bool buttons_changed = live_buttons != forwarded_buttons_;
    forwarded_buttons_ = live_buttons;
    out->mouse.buttons = live_buttons;
    if (motion != nullptr) {
        out->mouse.x = motion->x;
        out->mouse.y = motion->y;
        out->mouse.wheel = motion->wheel;
        out->mouse.pan = motion->pan;
    }
    out->mouse_changed = buttons_changed || (motion != nullptr && motion->has_motion());

    const uint16_t consumer = extra_consumer != 0 ? extra_consumer : source_consumer;
    if (consumer != forwarded_consumer_) {
        forwarded_consumer_ = consumer;
        out->consumer_changed = true;
    }
    out->consumer = forwarded_consumer_;
}

}  // namespace router
