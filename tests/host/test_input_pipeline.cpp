#include "check.hpp"
#include "router_core/input_pipeline.hpp"

using namespace router;

namespace {

DecodedInput keys(uint8_t modifiers, std::initializer_list<uint8_t> list) {
    DecodedInput in;
    in.has_keyboard = true;
    in.keyboard.modifiers = modifiers;
    size_t i = 0;
    for (uint8_t k : list) {
        in.keyboard.keys[i++] = k;
    }
    return in;
}

DecodedInput mouse(uint8_t buttons, int32_t x = 0, int32_t y = 0) {
    DecodedInput in;
    in.has_mouse = true;
    in.mouse.buttons = buttons;
    in.mouse.x = x;
    in.mouse.y = y;
    return in;
}

constexpr uint8_t kA = 0x04;
constexpr uint8_t kB = 0x05;
constexpr uint8_t kTwo = 0x1F;
constexpr uint8_t kLeftShift = 0x02;

}  // namespace

TEST(release_report_is_forwarded) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {kA}), &out);
    CHECK(out.keyboard_changed);
    CHECK(out.keyboard.contains(kA));
    p.on_input(0, keys(0, {}), &out);
    CHECK(out.keyboard_changed);
    CHECK(out.keyboard.empty());
}

TEST(two_keyboards_merge_and_detach_releases) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {kA}), &out);
    p.on_input(1, keys(kLeftShift, {kB}), &out);
    CHECK(out.keyboard.contains(kA));
    CHECK(out.keyboard.contains(kB));
    CHECK_EQ(out.keyboard.modifiers, kLeftShift);
    p.on_source_removed(1, &out);
    CHECK(out.keyboard_changed);
    CHECK(out.keyboard.contains(kA));
    CHECK(!out.keyboard.contains(kB));
    CHECK_EQ(out.keyboard.modifiers, 0);
}

TEST(rollover_report_holds_previous_state) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {kA}), &out);
    DecodedInput rollover = keys(0, {});
    rollover.keyboard_rollover = true;
    p.on_input(0, rollover, &out);
    CHECK(!out.keyboard_changed);
    CHECK(p.forwarded_keyboard().contains(kA));
}

TEST(scroll_lock_tap_goes_back_after_the_double_tap_window) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {usage::kScrollLock}), 1000, &out);
    CHECK(!out.keyboard_changed);
    CHECK(out.control.action == ControlAction::kNone);
    p.on_input(0, keys(0, {}), 1080, &out);
    CHECK(!out.keyboard_changed);
    CHECK(out.control.action == ControlAction::kNone);  // might be a double tap
    CHECK_EQ(p.next_deadline_ms(1080), InputPipeline::kDoubleTapMs);
    p.tick(1300, &out);
    CHECK(out.control.action == ControlAction::kNone);
    p.tick(1380, &out);
    CHECK(out.control.action == ControlAction::kPreviousSlot);
    p.tick(2000, &out);
    CHECK(out.control.action == ControlAction::kNone);
}

TEST(pause_instant_make_break_is_a_tap) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {usage::kPause}), 0, &out);
    p.on_input(0, keys(0, {}), 0, &out);
    p.tick(InputPipeline::kDoubleTapMs, &out);
    CHECK(out.control.action == ControlAction::kPreviousSlot);
}

TEST(scroll_lock_double_tap_is_next_slot) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {usage::kScrollLock}), 0, &out);
    p.on_input(0, keys(0, {}), 60, &out);
    p.on_input(0, keys(0, {usage::kScrollLock}), 250, &out);
    CHECK(out.control.action == ControlAction::kNone);
    p.on_input(0, keys(0, {}), 310, &out);
    CHECK(out.control.action == ControlAction::kNextSlot);
    CHECK(!out.keyboard_changed);
    p.tick(1000, &out);
    CHECK(out.control.action == ControlAction::kNone);  // the first tap was part of it
}

TEST(scroll_lock_hold_bypasses_hotkeys_for_30s) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {usage::kScrollLock}), 0, &out);
    CHECK_EQ(p.next_deadline_ms(0), InputPipeline::kHoldMs);
    p.tick(999, &out);
    CHECK(out.control.action == ControlAction::kNone);
    p.tick(1000, &out);
    CHECK(out.control.action == ControlAction::kHotkeysOff);
    CHECK(p.hotkeys_bypassed());
    p.on_input(0, keys(0, {}), 1200, &out);
    CHECK(!out.keyboard_changed);  // the holding press itself never reached the host
    p.tick(1600, &out);
    CHECK(out.control.action == ControlAction::kNone);  // and was not a tap

    // Bypassed: Scroll Lock, Pause and Scroll Lock + digit reach the host.
    p.on_input(0, keys(0, {usage::kScrollLock}), 5000, &out);
    CHECK(out.keyboard.contains(usage::kScrollLock));
    p.on_input(0, keys(0, {usage::kScrollLock, kTwo}), 5010, &out);
    CHECK(out.control.action == ControlAction::kNone);
    CHECK(out.keyboard.contains(kTwo));
    // Held when the bypass ends: the host sees it released.
    p.tick(1000 + InputPipeline::kBypassMs, &out);
    CHECK(out.control.action == ControlAction::kHotkeysOn);
    CHECK(out.keyboard_changed);
    CHECK(!out.keyboard.contains(usage::kScrollLock));
    p.on_input(0, keys(0, {}), 32000, &out);
    p.tick(33000, &out);
    CHECK(out.control.action == ControlAction::kNone);
    CHECK(!p.hotkeys_bypassed());
}

TEST(hotkeys_are_configurable) {
    InputPipeline p;
    PipelineOutput out;
    HotkeyConfig config;
    config.tap = HotkeyAction::kNextSlot;
    config.double_tap = HotkeyAction::kNone;
    config.hold = HotkeyAction::kPairOrClear;
    p.set_hotkeys(config);
    // No double tap configured: a tap fires on release, without waiting.
    p.on_input(0, keys(0, {usage::kScrollLock}), 0, &out);
    p.on_input(0, keys(0, {}), 50, &out);
    CHECK(out.control.action == ControlAction::kNextSlot);
    p.on_input(0, keys(0, {usage::kScrollLock}), 1000, &out);
    p.tick(2000, &out);
    CHECK(out.control.action == ControlAction::kPairOrClear);
    p.on_input(0, keys(0, {}), 2100, &out);
    CHECK(out.control.action == ControlAction::kNone);

    // Pause no longer a hotkey; chords off: both reach the host.
    config.pause = false;
    config.digit_select = false;
    p.set_hotkeys(config);
    p.on_input(0, keys(0, {usage::kPause}), 3000, &out);
    CHECK(out.keyboard.contains(usage::kPause));
    p.on_input(0, keys(0, {}), 3010, &out);
    CHECK(out.control.action == ControlAction::kNone);
    p.on_input(0, keys(0, {usage::kScrollLock}), 4000, &out);
    p.on_input(0, keys(0, {usage::kScrollLock, kTwo}), 4010, &out);
    CHECK(out.control.action == ControlAction::kNone);
    CHECK(out.keyboard.contains(kTwo));
    p.on_input(0, keys(0, {}), 4050, &out);
    CHECK(out.control.action == ControlAction::kNone);  // a chord, not a tap

    // Hold set to nothing: a long press does nothing at all.
    config.hold = HotkeyAction::kNone;
    p.set_hotkeys(config);
    p.on_input(0, keys(0, {usage::kScrollLock}), 5000, &out);
    p.tick(6500, &out);
    CHECK(out.control.action == ControlAction::kNone);
    p.on_input(0, keys(0, {}), 6600, &out);
    CHECK(out.control.action == ControlAction::kNone);
}

TEST(hotkey_action_names_round_trip) {
    for (HotkeyAction a : {HotkeyAction::kNone, HotkeyAction::kPreviousSlot, HotkeyAction::kNextSlot,
                           HotkeyAction::kBypass, HotkeyAction::kPairOrClear}) {
        HotkeyAction parsed = HotkeyAction::kNone;
        CHECK(parse_hotkey_action(hotkey_action_name(a), &parsed));
        CHECK(parsed == a);
    }
    HotkeyAction ignored;
    CHECK(!parse_hotkey_action("explode", &ignored));
}

TEST(scroll_lock_chord_selects_and_swallows_digit) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {usage::kScrollLock}), &out);
    p.on_input(0, keys(0, {usage::kScrollLock, kTwo}), &out);
    CHECK(out.control.action == ControlAction::kSelectSlot);
    CHECK_EQ(out.control.slot, 1);
    CHECK(!out.keyboard_changed);
    // Scroll Lock released first, digit still held: no cycle, digit not leaked.
    p.on_input(0, keys(0, {kTwo}), &out);
    CHECK(out.control.action == ControlAction::kNone);
    CHECK(!out.keyboard_changed);
    CHECK(p.forwarded_keyboard().empty());
    p.on_input(0, keys(0, {}), &out);
    CHECK(!out.keyboard_changed);
    // A fresh press of the digit is ordinary typing again.
    p.on_input(0, keys(0, {kTwo}), &out);
    CHECK(out.keyboard_changed);
    CHECK(out.keyboard.contains(kTwo));
}

TEST(held_keys_are_masked_after_context_switch) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(kLeftShift, {kA}), &out);
    p.mask_held_inputs(&out);
    CHECK(out.keyboard_changed);
    CHECK(out.keyboard.empty());
    // Still holding both: nothing forwarded.
    p.on_input(0, keys(kLeftShift, {kA}), &out);
    CHECK(p.forwarded_keyboard().empty());
    // Release 'a' and press it again: 'a' flows, shift is still masked.
    p.on_input(0, keys(kLeftShift, {}), &out);
    p.on_input(0, keys(kLeftShift, {kA}), &out);
    CHECK(out.keyboard.contains(kA));
    CHECK_EQ(out.keyboard.modifiers, 0);
    p.on_input(0, keys(0, {kA}), &out);
    p.on_input(0, keys(kLeftShift, {kA}), &out);
    CHECK_EQ(out.keyboard.modifiers, kLeftShift);
}

TEST(held_mouse_button_is_masked_after_context_switch) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(2, mouse(0x01), &out);
    CHECK_EQ(out.mouse.buttons, 0x01);
    p.mask_held_inputs(&out);
    CHECK(out.mouse_changed);
    CHECK_EQ(out.mouse.buttons, 0);
    p.on_input(2, mouse(0x01, 5, 0), &out);
    CHECK_EQ(out.mouse.buttons, 0);
    CHECK_EQ(out.mouse.x, 5);
    p.on_input(2, mouse(0x00), &out);
    p.on_input(2, mouse(0x01), &out);
    CHECK_EQ(out.mouse.buttons, 0x01);
}

TEST(passkey_capture_collects_digits_and_submits_on_enter) {
    InputPipeline p;
    PipelineOutput out;
    p.set_passkey_capture(true);
    const uint8_t digits[] = {0x1E, 0x1F, 0x20, 0x59, 0x27, 0x26};  // 1 2 3 kp1 0 9
    for (uint8_t d : digits) {
        p.on_input(0, keys(0, {d}), &out);
        CHECK(!out.keyboard_changed);
        p.on_input(0, keys(0, {}), &out);
    }
    CHECK_EQ(p.passkey_digits(), 6);
    p.on_input(0, keys(0, {usage::kEnter}), &out);
    CHECK(out.passkey.action == PasskeyAction::kSubmit);
    CHECK_EQ(out.passkey.value, 123109u);
    CHECK(!out.keyboard_changed);
    // Capture ends while Enter is still held: it must not reach the host.
    p.set_passkey_capture(false);
    p.on_input(0, keys(0, {usage::kEnter}), &out);
    CHECK(p.forwarded_keyboard().empty());
}

TEST(passkey_partial_code_is_not_submitted_and_backspace_works) {
    InputPipeline p;
    PipelineOutput out;
    p.set_passkey_capture(true);
    p.on_input(0, keys(0, {0x1E}), &out);
    p.on_input(0, keys(0, {}), &out);
    p.on_input(0, keys(0, {0x1F}), &out);
    p.on_input(0, keys(0, {}), &out);
    p.on_input(0, keys(0, {usage::kBackspace}), &out);
    CHECK(out.passkey.action == PasskeyAction::kEdited);
    CHECK_EQ(out.passkey.digits, 1);
    p.on_input(0, keys(0, {}), &out);
    p.on_input(0, keys(0, {usage::kEnter}), &out);
    CHECK(out.passkey.action == PasskeyAction::kNone);
    p.on_input(0, keys(0, {}), &out);
    p.on_input(0, keys(0, {usage::kEscape}), &out);
    CHECK(out.passkey.action == PasskeyAction::kCancel);
}

TEST(extra_mouse_buttons_become_consumer_back_forward) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(2, mouse(0x08), &out);
    CHECK(out.consumer_changed);
    CHECK_EQ(out.consumer, usage::kAcBack);
    CHECK_EQ(out.mouse.buttons, 0);
    p.on_input(2, mouse(0x00), &out);
    CHECK(out.consumer_changed);
    CHECK_EQ(out.consumer, 0);
    p.on_input(2, mouse(0x10), &out);
    CHECK_EQ(out.consumer, usage::kAcForward);
    p.on_input(2, mouse(0x00), &out);

    p.set_extra_button_mode(ExtraButtonMode::kMouse);
    p.on_input(2, mouse(0x08), &out);
    CHECK(!out.consumer_changed);
    CHECK_EQ(out.mouse.buttons, 0x08);
}

TEST(keyboard_power_is_blocked) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(0, keys(0, {usage::kKeyboardPower, kA}), &out);
    CHECK(out.keyboard.contains(kA));
    CHECK(!out.keyboard.contains(usage::kKeyboardPower));
}

TEST(mouse_motion_without_button_change_reports_motion) {
    InputPipeline p;
    PipelineOutput out;
    p.on_input(2, mouse(0x00, 3, -4), &out);
    CHECK(out.mouse_changed);
    CHECK_EQ(out.mouse.x, 3);
    CHECK_EQ(out.mouse.y, -4);
    p.on_input(2, mouse(0x00, 0, 0), &out);
    CHECK(!out.mouse_changed);
}
