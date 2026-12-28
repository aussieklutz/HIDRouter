//! Input policy (port of `router_core/input_pipeline.{hpp,cpp}`).
//!
//! Merges every USB/injected source into one forwarded HID state and applies
//! the router's policy: control-key consumption, blocked usages, key masking
//! after a context switch, passkey capture and extra mouse buttons.

use crate::hid::{usage, DecodedInput, KeyboardState, MouseSample};
use crate::MAX_KEYS;
use crate::reached;
use crate::SLOT_COUNT;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ExtraButtonMode {
    #[default]
    Consumer,
    Mouse,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ControlAction {
    #[default]
    None,
    NextSlot,
    SelectSlot,
    PreviousSlot,
    PairOrClear,
    HotkeysOff,
    HotkeysOn,
}

/// What a hotkey gesture does (configurable per gesture).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum HotkeyAction {
    #[default]
    None,
    PreviousSlot,
    NextSlot,
    Bypass,
    PairOrClear,
}

pub fn hotkey_action_name(action: HotkeyAction) -> &'static str {
    match action {
        HotkeyAction::None => "none",
        HotkeyAction::PreviousSlot => "previous",
        HotkeyAction::NextSlot => "next",
        HotkeyAction::Bypass => "bypass",
        HotkeyAction::PairOrClear => "pair_clear",
    }
}

pub fn parse_hotkey_action(name: &str) -> Option<HotkeyAction> {
    [
        HotkeyAction::None,
        HotkeyAction::PreviousSlot,
        HotkeyAction::NextSlot,
        HotkeyAction::Bypass,
        HotkeyAction::PairOrClear,
    ]
    .into_iter()
    .find(|&a| hotkey_action_name(a) == name)
}

/// Scroll Lock (and/or Pause) gestures. A tap waits `DOUBLE_TAP_MS` for a second
/// tap unless `double_tap` does nothing.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HotkeyConfig {
    pub tap: HotkeyAction,
    pub double_tap: HotkeyAction,
    pub hold: HotkeyAction,
    pub digit_select: bool,
    pub scroll_lock: bool,
    pub pause: bool,
}

impl Default for HotkeyConfig {
    fn default() -> Self {
        Self {
            tap: HotkeyAction::PreviousSlot,
            double_tap: HotkeyAction::NextSlot,
            hold: HotkeyAction::Bypass,
            digit_select: true,
            scroll_lock: true,
            pause: true,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ControlEvent {
    pub action: ControlAction,
    pub slot: i32,
}

impl Default for ControlEvent {
    fn default() -> Self {
        Self {
            action: ControlAction::None,
            slot: -1,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum PasskeyAction {
    #[default]
    None,
    Edited,
    Submit,
    Cancel,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PasskeyEvent {
    pub action: PasskeyAction,
    /// Digits currently typed.
    pub digits: u8,
    /// For `Submit`.
    pub value: u32,
}

/// Result of feeding one input into the pipeline.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PipelineOutput {
    pub keyboard_changed: bool,
    pub keyboard: KeyboardState,
    pub mouse_changed: bool,
    pub mouse: MouseSample,
    pub consumer_changed: bool,
    pub consumer: u16,
    pub control: ControlEvent,
    pub passkey: PasskeyEvent,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct BitSet256 {
    bits: [u64; 4],
}

impl BitSet256 {
    fn set(&mut self, i: u8) {
        let i = i as usize;
        self.bits[i / 64] |= 1u64 << (i % 64);
    }

    fn reset(&mut self, i: u8) {
        let i = i as usize;
        self.bits[i / 64] &= !(1u64 << (i % 64));
    }

    fn test(&self, i: u8) -> bool {
        let i = i as usize;
        (self.bits[i / 64] >> (i % 64)) & 1 != 0
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct Source {
    active: bool,
    keyboard: KeyboardState,
    buttons: u8,
    consumer: u16,
}

/// Returns 1..=9 / 0 for digit usages (top row or keypad), `None` otherwise.
fn digit_value(key: u8) -> Option<i32> {
    if (usage::KEY1..=usage::KEY9).contains(&key) {
        return Some((key - usage::KEY1 + 1) as i32);
    }
    if key == usage::KEY0 || key == usage::KEYPAD0 {
        return Some(0);
    }
    if (usage::KEYPAD1..=usage::KEYPAD9).contains(&key) {
        return Some((key - usage::KEYPAD1 + 1) as i32);
    }
    None
}

fn newly_pressed(now: &KeyboardState, before: &KeyboardState, key: u8) -> bool {
    key != 0 && now.contains(key) && !before.contains(key)
}

/// Not thread-safe; owned by the router task.
const MAX_SOURCES: usize = 16;

#[derive(Clone, Debug)]
pub struct InputPipeline {
    sources: [Source; MAX_SOURCES],
    extra_button_mode: ExtraButtonMode,
    previous_merged: KeyboardState,
    hotkeys: HotkeyConfig,
    now_ms: u32,

    chord_active: bool,
    chord_used: bool,
    hold_fired: bool,
    second_press: bool,
    press_ms: u32,
    tap_pending: bool,
    tap_released_ms: u32,
    bypass: bool,
    bypass_until_ms: u32,
    consumed_keys: BitSet256,

    masked_keys: BitSet256,
    masked_modifiers: u8,
    masked_buttons: u8,
    masked_consumer: u16,

    passkey_capture: bool,
    passkey_digits: [u8; 6],
    passkey_length: u8,

    forwarded_keyboard: KeyboardState,
    forwarded_buttons: u8,
    forwarded_consumer: u16,
}

impl Default for InputPipeline {
    fn default() -> Self {
        Self {
            sources: [Source::default(); MAX_SOURCES],
            extra_button_mode: ExtraButtonMode::default(),
            previous_merged: KeyboardState::default(),
            hotkeys: HotkeyConfig::default(),
            now_ms: 0,
            chord_active: false,
            chord_used: false,
            hold_fired: false,
            second_press: false,
            press_ms: 0,
            tap_pending: false,
            tap_released_ms: 0,
            bypass: false,
            bypass_until_ms: 0,
            consumed_keys: BitSet256::default(),
            masked_keys: BitSet256::default(),
            masked_modifiers: 0,
            masked_buttons: 0,
            masked_consumer: 0,
            passkey_capture: false,
            passkey_digits: [0; 6],
            passkey_length: 0,
            forwarded_keyboard: KeyboardState::default(),
            forwarded_buttons: 0,
            forwarded_consumer: 0,
        }
    }
}

impl InputPipeline {
    pub const MAX_SOURCES: usize = 16;
    pub const INJECTED_SOURCE: u8 = Self::MAX_SOURCES as u8 - 1;
    pub const DOUBLE_TAP_MS: u32 = 300;
    pub const HOLD_MS: u32 = 1000;
    pub const BYPASS_MS: u32 = 30000;

    pub fn new() -> Self {
        Self::default()
    }

    pub fn set_extra_button_mode(&mut self, mode: ExtraButtonMode) {
        self.extra_button_mode = mode;
    }

    pub fn extra_button_mode(&self) -> ExtraButtonMode {
        self.extra_button_mode
    }

    pub fn set_hotkeys(&mut self, config: HotkeyConfig) {
        self.hotkeys = config;
        self.tap_pending = false;
    }

    pub fn hotkeys(&self) -> &HotkeyConfig {
        &self.hotkeys
    }

    pub fn on_input(&mut self, source: u8, input: &DecodedInput, now_ms: u32) -> PipelineOutput {
        let mut out = PipelineOutput::default();
        self.now_ms = now_ms;
        let idx = source as usize;
        if idx >= Self::MAX_SOURCES {
            return out;
        }
        let src = &mut self.sources[idx];
        src.active = true;
        // A rollover/error report carries no usable key state: keep the previous one.
        if input.has_keyboard && !input.keyboard_rollover {
            src.keyboard = input.keyboard;
        }
        if input.has_mouse {
            src.buttons = input.mouse.buttons & 0x1F;
        }
        if input.has_consumer {
            src.consumer = input.consumer;
        }
        let motion = if input.has_mouse {
            Some(input.mouse)
        } else {
            None
        };
        self.recompute(motion, &mut out);
        out
    }

    pub fn on_source_removed(&mut self, source: u8) -> PipelineOutput {
        let mut out = PipelineOutput::default();
        let idx = source as usize;
        if idx >= Self::MAX_SOURCES {
            return out;
        }
        self.sources[idx] = Source::default();
        self.recompute(None, &mut out);
        out
    }

    pub fn mask_held_inputs(&mut self) -> PipelineOutput {
        let mut out = PipelineOutput::default();
        let merged = self.merge_keyboard().unwrap_or(self.previous_merged);
        for &key in merged.keys.iter() {
            if key != 0 {
                self.masked_keys.set(key);
            }
        }
        self.masked_modifiers |= merged.modifiers;
        let mut buttons = 0u8;
        for src in self.sources.iter() {
            buttons |= src.buttons;
        }
        self.masked_buttons |= buttons;
        self.masked_consumer = 0;
        for src in self.sources.iter() {
            if src.consumer != 0 {
                self.masked_consumer = src.consumer;
                break;
            }
        }
        self.recompute(None, &mut out);
        out
    }

    pub fn set_passkey_capture(&mut self, enabled: bool) {
        if self.passkey_capture && !enabled {
            // Keys still held when capture ends (typically Enter) must not leak
            // to the host as fresh presses.
            for &key in self.previous_merged.keys.iter() {
                if key != 0 {
                    self.masked_keys.set(key);
                }
            }
            self.masked_modifiers |= self.previous_merged.modifiers;
        }
        self.passkey_capture = enabled;
        self.passkey_digits = [0; 6];
        self.passkey_length = 0;
    }

    pub fn passkey_capture(&self) -> bool {
        self.passkey_capture
    }

    pub fn passkey_digits(&self) -> u8 {
        self.passkey_length
    }

    pub fn forwarded_keyboard(&self) -> &KeyboardState {
        &self.forwarded_keyboard
    }

    pub fn forwarded_buttons(&self) -> u8 {
        self.forwarded_buttons
    }

    pub fn forwarded_consumer(&self) -> u16 {
        self.forwarded_consumer
    }

    pub fn tick(&mut self, now_ms: u32) -> PipelineOutput {
        let mut out = PipelineOutput::default();
        self.now_ms = now_ms;
        if self.chord_active
            && !self.chord_used
            && !self.hold_fired
            && self.hotkeys.hold != HotkeyAction::None
            && reached(now_ms, self.press_ms.wrapping_add(Self::HOLD_MS))
        {
            self.hold_fired = true;
            self.second_press = false;
            self.fire(self.hotkeys.hold, self.previous_merged, &mut out);
        } else if self.tap_pending
            && reached(now_ms, self.tap_released_ms.wrapping_add(Self::DOUBLE_TAP_MS))
        {
            self.tap_pending = false;
            self.fire(self.hotkeys.tap, self.previous_merged, &mut out);
        } else if self.bypass && reached(now_ms, self.bypass_until_ms) {
            self.bypass = false;
            // A hotkey still held stops being forwarded: the host sees it released.
            self.recompute(None, &mut out);
            out.control = ControlEvent {
                action: ControlAction::HotkeysOn,
                slot: -1,
            };
        }
        out
    }

    /// Milliseconds until `tick()` has something to do (`u32::MAX`: nothing).
    pub fn next_deadline_ms(&self, now_ms: u32) -> u32 {
        let mut wait = u32::MAX;
        let mut consider = |deadline: u32| {
            let delta = now_ms.wrapping_sub(deadline) as i32;
            let until = if delta >= 0 { 0 } else { delta.unsigned_abs() };
            wait = wait.min(until);
        };
        if self.chord_active && !self.chord_used && !self.hold_fired && self.hotkeys.hold != HotkeyAction::None {
            consider(self.press_ms.wrapping_add(Self::HOLD_MS));
        }
        if self.tap_pending {
            consider(self.tap_released_ms.wrapping_add(Self::DOUBLE_TAP_MS));
        }
        if self.bypass {
            consider(self.bypass_until_ms);
        }
        wait
    }

    pub fn hotkeys_bypassed(&self) -> bool {
        self.bypass
    }

    pub fn bypass_remaining_ms(&self, now_ms: u32) -> u32 {
        if !self.bypass || reached(now_ms, self.bypass_until_ms) {
            0
        } else {
            self.bypass_until_ms.wrapping_sub(now_ms)
        }
    }

    fn is_control_key(&self, key: u8) -> bool {
        (key == usage::SCROLL_LOCK && self.hotkeys.scroll_lock)
            || (key == usage::PAUSE && self.hotkeys.pause)
    }

    fn control_down(&self, state: &KeyboardState) -> bool {
        (self.hotkeys.scroll_lock && state.contains(usage::SCROLL_LOCK))
            || (self.hotkeys.pause && state.contains(usage::PAUSE))
    }

    fn is_blocked_key(key: u8) -> bool {
        key == usage::KEYBOARD_POWER
    }

    fn is_blocked_consumer(consumption: u16) -> bool {
        consumption == usage::CONSUMER_POWER || consumption == usage::CONSUMER_SLEEP
    }

    fn merge_keyboard(&self) -> Option<KeyboardState> {
        let mut merged = KeyboardState::default();
        let mut count = 0usize;
        for src in self.sources.iter() {
            if !src.active {
                continue;
            }
            merged.modifiers |= src.keyboard.modifiers;
            for &key in src.keyboard.keys.iter() {
                if key == 0 || merged.contains(key) {
                    continue;
                }
                if count >= MAX_KEYS {
                    return None;
                }
                merged.keys[count] = key;
                count += 1;
            }
        }
        Some(merged)
    }

    fn fire(&mut self, action: HotkeyAction, merged: KeyboardState, out: &mut PipelineOutput) {
        match action {
            HotkeyAction::None => {}
            HotkeyAction::PreviousSlot => {
                out.control = ControlEvent {
                    action: ControlAction::PreviousSlot,
                    slot: -1,
                };
            }
            HotkeyAction::NextSlot => {
                out.control = ControlEvent {
                    action: ControlAction::NextSlot,
                    slot: -1,
                };
            }
            HotkeyAction::PairOrClear => {
                out.control = ControlEvent {
                    action: ControlAction::PairOrClear,
                    slot: -1,
                };
            }
            HotkeyAction::Bypass => {
                self.bypass = true;
                self.bypass_until_ms = self.now_ms.wrapping_add(Self::BYPASS_MS);
                self.tap_pending = false;
                // The key that started it stays the router's until released, so
                // the host does not see a stray Scroll Lock press.
                for &key in merged.keys.iter() {
                    if self.is_control_key(key) {
                        self.consumed_keys.set(key);
                    }
                }
                out.control = ControlEvent {
                    action: ControlAction::HotkeysOff,
                    slot: -1,
                };
            }
        }
    }

    fn run_control_policy(&mut self, merged: &KeyboardState, out: &mut PipelineOutput) {
        if self.bypass {
            return; // hotkeys off: everything reaches the host until tick() ends it
        }
        let chord_down = self.control_down(merged);
        let chord_was_down = self.control_down(&self.previous_merged);

        if chord_down && !chord_was_down {
            self.chord_active = true;
            self.chord_used = false;
            self.hold_fired = false;
            self.press_ms = self.now_ms;
            self.second_press = self.tap_pending
                && !reached(
                    self.now_ms,
                    self.tap_released_ms.wrapping_add(Self::DOUBLE_TAP_MS),
                );
            if self.tap_pending && !self.second_press {
                self.fire(self.hotkeys.tap, *merged, out); // tick() was late: the tap still counts
            }
            self.tap_pending = false;
        }

        if self.chord_active && chord_down {
            for &key in merged.keys.iter() {
                if !newly_pressed(merged, &self.previous_merged, key) || self.is_control_key(key) {
                    continue;
                }
                // Anything pressed with the hotkey held makes it a chord, not a tap.
                self.chord_used = true;
                self.second_press = false;
                if !self.hotkeys.digit_select {
                    continue; // chords off: the key reaches the host
                }
                self.consumed_keys.set(key);
                if let Some(digit) = digit_value(key) {
                    if (1..=SLOT_COUNT as i32).contains(&digit) {
                        out.control = ControlEvent {
                            action: ControlAction::SelectSlot,
                            slot: digit - 1,
                        };
                    }
                }
            }
        }

        if self.chord_active && !chord_down {
            let long_press = reached(self.now_ms, self.press_ms.wrapping_add(Self::HOLD_MS));
            if !self.chord_used && !self.hold_fired && !long_press {
                if self.second_press {
                    self.fire(self.hotkeys.double_tap, *merged, out);
                } else if self.hotkeys.double_tap == HotkeyAction::None {
                    self.fire(self.hotkeys.tap, *merged, out); // nothing to wait for
                } else {
                    self.tap_pending = true;
                    self.tap_released_ms = self.now_ms;
                }
            }
            self.chord_active = false;
            self.chord_used = false;
            self.hold_fired = false;
            self.second_press = false;
        }
    }

    fn run_passkey_capture(&mut self, merged: &KeyboardState, out: &mut PipelineOutput) {
        for &key in merged.keys.iter() {
            if !newly_pressed(merged, &self.previous_merged, key) || self.consumed_keys.test(key) {
                continue;
            }
            if let Some(digit) = digit_value(key) {
                if self.passkey_length < self.passkey_digits.len() as u8 {
                    self.passkey_digits[self.passkey_length as usize] = digit as u8;
                    self.passkey_length += 1;
                }
                out.passkey = PasskeyEvent {
                    action: PasskeyAction::Edited,
                    digits: self.passkey_length,
                    value: 0,
                };
            } else if key == usage::BACKSPACE {
                if self.passkey_length > 0 {
                    self.passkey_length -= 1;
                }
                out.passkey = PasskeyEvent {
                    action: PasskeyAction::Edited,
                    digits: self.passkey_length,
                    value: 0,
                };
            } else if key == usage::ESCAPE {
                self.passkey_length = 0;
                out.passkey = PasskeyEvent {
                    action: PasskeyAction::Cancel,
                    digits: 0,
                    value: 0,
                };
                return;
            } else if key == usage::ENTER || key == usage::KEYPAD_ENTER {
                if self.passkey_length == self.passkey_digits.len() as u8 {
                    let mut value = 0u32;
                    for &d in self.passkey_digits.iter() {
                        value = value * 10 + d as u32;
                    }
                    self.passkey_length = 0;
                    out.passkey = PasskeyEvent {
                        action: PasskeyAction::Submit,
                        digits: 6,
                        value,
                    };
                    return;
                }
                // A partial code is never submitted.
            }
        }
    }

    fn recompute(&mut self, motion: Option<MouseSample>, out: &mut PipelineOutput) {
        let merged = self.merge_keyboard().unwrap_or(self.previous_merged);

        for key in 0..256u16 {
            let key = key as u8;
            if !merged.contains(key) {
                self.consumed_keys.reset(key);
                self.masked_keys.reset(key);
            }
        }
        self.masked_modifiers &= merged.modifiers;

        self.run_control_policy(&merged, out);
        if self.passkey_capture {
            self.run_passkey_capture(&merged, out);
        }

        let mut forwarded = KeyboardState::default();
        if !self.passkey_capture {
            forwarded.modifiers = merged.modifiers & !self.masked_modifiers;
            let mut index = 0usize;
            for &key in merged.keys.iter() {
                let control = self.is_control_key(key) && !self.bypass;
                if key == 0
                    || control
                    || Self::is_blocked_key(key)
                    || self.consumed_keys.test(key)
                    || self.masked_keys.test(key)
                {
                    continue;
                }
                forwarded.keys[index] = key;
                index += 1;
            }
        }
        self.previous_merged = merged;
        if forwarded != self.forwarded_keyboard {
            self.forwarded_keyboard = forwarded;
            out.keyboard_changed = true;
        }
        out.keyboard = self.forwarded_keyboard;

        let mut merged_buttons = 0u8;
        let mut source_consumer = 0u16;
        for src in self.sources.iter() {
            merged_buttons |= src.buttons;
            if source_consumer == 0 && src.consumer != 0 && !Self::is_blocked_consumer(src.consumer) {
                source_consumer = src.consumer;
            }
        }
        self.masked_buttons &= merged_buttons;
        if self.masked_consumer != 0 && source_consumer != self.masked_consumer {
            self.masked_consumer = 0;
        }
        if source_consumer == self.masked_consumer {
            source_consumer = 0;
        }

        let mut live_buttons = merged_buttons & !self.masked_buttons;
        let mut extra_consumer = 0u16;
        if self.extra_button_mode == ExtraButtonMode::Consumer {
            if live_buttons & 0x08 != 0 {
                extra_consumer = usage::AC_BACK;
            } else if live_buttons & 0x10 != 0 {
                extra_consumer = usage::AC_FORWARD;
            }
            live_buttons &= 0x07;
        }

        let buttons_changed = live_buttons != self.forwarded_buttons;
        self.forwarded_buttons = live_buttons;
        out.mouse.buttons = live_buttons;
        if let Some(motion) = motion {
            out.mouse.x = motion.x;
            out.mouse.y = motion.y;
            out.mouse.wheel = motion.wheel;
            out.mouse.pan = motion.pan;
        }
        out.mouse_changed = buttons_changed || motion.map(|m| m.has_motion()).unwrap_or(false);

        let consumer = if extra_consumer != 0 {
            extra_consumer
        } else {
            source_consumer
        };
        if consumer != self.forwarded_consumer {
            self.forwarded_consumer = consumer;
            out.consumer_changed = true;
        }
        out.consumer = self.forwarded_consumer;
    }
}
