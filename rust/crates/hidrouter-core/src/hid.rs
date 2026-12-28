//! Core HID types (port of `router_core/hid_types.hpp`).

use crate::MAX_KEYS;

/// Keyboard/Keypad page (0x07) usages used by the router's policy.
pub mod usage {
    pub const ERROR_ROLL_OVER: u8 = 0x01;
    pub const KEY1: u8 = 0x1E;
    pub const KEY9: u8 = 0x26;
    pub const KEY0: u8 = 0x27;
    pub const ENTER: u8 = 0x28;
    pub const ESCAPE: u8 = 0x29;
    pub const BACKSPACE: u8 = 0x2A;
    pub const SCROLL_LOCK: u8 = 0x47;
    pub const PAUSE: u8 = 0x48;
    pub const KEYPAD1: u8 = 0x59;
    pub const KEYPAD9: u8 = 0x61;
    pub const KEYPAD0: u8 = 0x62;
    pub const KEYPAD_ENTER: u8 = 0x58;
    pub const KEYBOARD_POWER: u8 = 0x66;
    pub const LEFT_CONTROL: u8 = 0xE0;
    pub const RIGHT_GUI: u8 = 0xE7;

    /// Consumer page (0x0C) usages.
    pub const AC_BACK: u16 = 0x0224;
    pub const AC_FORWARD: u16 = 0x0225;
    pub const CONSUMER_POWER: u16 = 0x0030;
    pub const CONSUMER_SLEEP: u16 = 0x0032;
}

/// HID usage pages the router understands.
pub mod page {
    pub const GENERIC_DESKTOP: u16 = 0x01;
    pub const KEYBOARD: u16 = 0x07;
    pub const LED: u16 = 0x08;
    pub const BUTTON: u16 = 0x09;
    pub const CONSUMER: u16 = 0x0C;
}

/// Lock LED bits as used in a boot keyboard output report.
pub mod led {
    pub const NUM_LOCK: u8 = 0x01;
    pub const CAPS_LOCK: u8 = 0x02;
    pub const SCROLL_LOCK: u8 = 0x04;
}

/// The six keys plus the modifier byte a boot keyboard reports.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct KeyboardState {
    pub modifiers: u8,
    pub keys: [u8; MAX_KEYS],
}

impl KeyboardState {
    pub fn empty(&self) -> bool {
        self.modifiers == 0 && self.keys.iter().all(|&k| k == 0)
    }

    pub fn contains(&self, key: u8) -> bool {
        self.keys.contains(&key)
    }
}

/// One decoded mouse sample. Motion is relative.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MouseSample {
    pub buttons: u8,
    pub x: i32,
    pub y: i32,
    pub wheel: i32,
    pub pan: i32,
}

impl MouseSample {
    pub fn has_motion(&self) -> bool {
        self.x != 0 || self.y != 0 || self.wheel != 0 || self.pan != 0
    }
}

/// Everything one USB input report can carry after descriptor decoding.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct DecodedInput {
    pub has_keyboard: bool,
    pub keyboard_rollover: bool,
    pub keyboard: KeyboardState,
    pub has_mouse: bool,
    pub mouse: MouseSample,
    pub has_consumer: bool,
    pub consumer: u16,
}
