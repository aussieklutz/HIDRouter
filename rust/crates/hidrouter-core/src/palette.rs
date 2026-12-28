//! The eight slot colours (port of `router_core/slot_palette.hpp`).
//!
//! A slot's colour names it and lights the router's and its receiver's LED.
//! Each colour is used by at most one slot; the colour belongs to the slot
//! number, so swapping slots leaves colours in place and moves the hosts.

use crate::SLOT_COUNT;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Rgb {
    pub r: u8,
    pub g: u8,
    pub b: u8,
}

pub const COUNT: usize = 8;
pub const NONE: u8 = 0xFF;

pub const NAMES: [&str; COUNT] = [
    "red", "green", "blue", "white", "cyan", "orange", "purple", "magenta",
];
pub const UPPER_NAMES: [&str; COUNT] = [
    "RED", "GREEN", "BLUE", "WHITE", "CYAN", "ORANGE", "PURPLE", "MAGENTA",
];

/// LED levels, kept low: a WS2812 at full drive is blinding and warm.
pub const COLORS: [Rgb; COUNT] = [
    Rgb { r: 40, g: 0, b: 0 },
    Rgb { r: 0, g: 40, b: 0 },
    Rgb { r: 0, g: 0, b: 48 },
    Rgb { r: 28, g: 28, b: 28 },
    Rgb { r: 0, g: 32, b: 32 },
    Rgb { r: 44, g: 14, b: 0 },
    Rgb { r: 18, g: 0, b: 44 },
    Rgb { r: 36, g: 0, b: 36 },
];

/// Slots 1-6 start as red, green, blue, white, cyan, orange.
pub const DEFAULTS: [u8; SLOT_COUNT] = [0, 1, 2, 3, 4, 5];

pub fn valid(index: u8) -> bool {
    (index as usize) < COUNT
}

pub fn rgb(index: u8) -> Rgb {
    if valid(index) {
        COLORS[index as usize]
    } else {
        Rgb { r: 8, g: 8, b: 8 }
    }
}

/// Accepts any case. Returns `NONE` when unknown.
pub fn find(name: &str) -> u8 {
    for (i, candidate) in NAMES.iter().enumerate() {
        if name.eq_ignore_ascii_case(candidate) {
            return i as u8;
        }
    }
    NONE
}
