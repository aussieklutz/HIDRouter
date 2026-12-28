//! The BLE-side HID contract (port of `router_core/ble_report_map.{hpp,cpp}`).
//!
//! The report map, report IDs and payload sizes must agree; the host tests
//! parse the map with the same parser used for USB devices and check every
//! constant here.

use crate::hid::{KeyboardState, MouseSample};
use crate::MAX_KEYS;

pub const KEYBOARD_REPORT_ID: u8 = 1;
pub const MOUSE_REPORT_ID: u8 = 2;
pub const CONSUMER_REPORT_ID: u8 = 3;

pub const KEYBOARD_INPUT_SIZE: usize = 8; // modifiers, reserved, 6 keys
pub const KEYBOARD_OUTPUT_SIZE: usize = 1; // lock LEDs
pub const MOUSE_INPUT_SIZE: usize = 7; // buttons, X16, Y16, wheel, pan
pub const CONSUMER_INPUT_SIZE: usize = 2; // one 16-bit consumer usage
pub const BOOT_KEYBOARD_INPUT_SIZE: usize = 8;
pub const BOOT_MOUSE_INPUT_SIZE: usize = 3;

/// Bump whenever the GATT attribute layout changes.
pub const GATT_LAYOUT_VERSION: u16 = 2;

#[rustfmt::skip]
pub const REPORT_MAP: &[u8] = &[
    // Keyboard, report ID 1
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,        //   Usage Minimum (Left Control)
    0x29, 0xE7,        //   Usage Maximum (Right GUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)   modifiers
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x01,        //   Input (Constant)                   reserved
    0x95, 0x05,        //   Report Count (5)
    0x75, 0x01,        //   Report Size (1)
    0x05, 0x08,        //   Usage Page (LEDs)
    0x19, 0x01,        //   Usage Minimum (Num Lock)
    0x29, 0x05,        //   Usage Maximum (Kana)
    0x91, 0x02,        //   Output (Data, Variable, Absolute)  lock LEDs
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x03,        //   Report Size (3)
    0x91, 0x01,        //   Output (Constant)                  padding
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x00,  //   Logical Maximum (255) - two bytes, "25 FF" would be -1
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x00,  //   Usage Maximum (255)
    0x81, 0x00,        //   Input (Data, Array)                 6 keys
    0xC0,              // End Collection

    // Mouse, report ID 2
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x02,        // Usage (Mouse)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x02,        //   Report ID (2)
    0x09, 0x01,        //   Usage (Pointer)
    0xA1, 0x00,        //   Collection (Physical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (1)
    0x29, 0x05,        //     Usage Maximum (5)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x95, 0x05,        //     Report Count (5)
    0x75, 0x01,        //     Report Size (1)
    0x81, 0x02,        //     Input (Data, Variable, Absolute)
    0x95, 0x01,        //     Report Count (1)
    0x75, 0x03,        //     Report Size (3)
    0x81, 0x01,        //     Input (Constant)
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x09, 0x31,        //     Usage (Y)
    0x16, 0x01, 0x80,  //     Logical Minimum (-32767)
    0x26, 0xFF, 0x7F,  //     Logical Maximum (32767)
    0x75, 0x10,        //     Report Size (16)
    0x95, 0x02,        //     Report Count (2)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x09, 0x38,        //     Usage (Wheel)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7F,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x05, 0x0C,        //     Usage Page (Consumer)
    0x0A, 0x38, 0x02,  //     Usage (AC Pan)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7F,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0xC0,              //   End Collection
    0xC0,              // End Collection

    // Consumer control, report ID 3
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x03,        //   Report ID (3)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x03,  //   Logical Maximum (1023)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x03,  //   Usage Maximum (1023)
    0x75, 0x10,        //   Report Size (16)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data, Array)
    0xC0,              // End Collection
];

fn clamp_take(value: &mut i32, limit: i32) -> i32 {
    let taken = (*value).clamp(-limit, limit);
    *value -= taken;
    taken
}

pub fn encode_keyboard(state: &KeyboardState, out: &mut [u8; KEYBOARD_INPUT_SIZE]) {
    out[0] = state.modifiers;
    out[1] = 0;
    out[2..2 + MAX_KEYS].copy_from_slice(&state.keys);
}

/// Encodes and clamps; returns the motion that did not fit so the caller can
/// carry it.
pub fn encode_mouse(sample: &MouseSample, out: &mut [u8; MOUSE_INPUT_SIZE]) -> MouseSample {
    let mut rest = *sample;
    let x = clamp_take(&mut rest.x, 32767) as i16;
    let y = clamp_take(&mut rest.y, 32767) as i16;
    let wheel = clamp_take(&mut rest.wheel, 127) as i8;
    let pan = clamp_take(&mut rest.pan, 127) as i8;
    out[0] = sample.buttons & 0x1F;
    out[1] = (x as u16 & 0xFF) as u8;
    out[2] = ((x as u16 >> 8) & 0xFF) as u8;
    out[3] = (y as u16 & 0xFF) as u8;
    out[4] = ((y as u16 >> 8) & 0xFF) as u8;
    out[5] = wheel as u8;
    out[6] = pan as u8;
    rest
}

pub fn encode_boot_mouse(sample: &MouseSample, out: &mut [u8; BOOT_MOUSE_INPUT_SIZE]) -> MouseSample {
    let mut rest = *sample;
    out[0] = sample.buttons & 0x07;
    out[1] = clamp_take(&mut rest.x, 127) as i8 as u8;
    out[2] = clamp_take(&mut rest.y, 127) as i8 as u8;
    rest.wheel = 0;
    rest.pan = 0;
    rest
}

pub fn encode_consumer(usage: u16, out: &mut [u8; CONSUMER_INPUT_SIZE]) {
    out[0] = usage as u8;
    out[1] = (usage >> 8) as u8;
}
