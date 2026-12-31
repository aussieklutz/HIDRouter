//! HID Router portable core.
//!
//! This is a direct port of the firmware's `router_core` C++ component: the
//! framing and policy that both the ESP32-S3 router and its USB receivers run.
//! Everything here is `no_std` (plus `alloc` for descriptor parsing) and free of
//! hardware dependencies, so it is unit-tested on the host and linked into the
//! device firmware unchanged.

#![cfg_attr(not(test), no_std)]
#![allow(clippy::needless_range_loop)]

extern crate alloc;

#[cfg(test)]
extern crate std;

pub mod ble_report_map;
pub mod dongle;
pub mod hid;
pub mod hid_descriptor;
pub mod input_pipeline;
pub mod json;
pub mod key_watch;
pub mod link_controller;
pub mod palette;
pub mod report_scheduler;

#[cfg(test)]
mod tests;

/// Slots 1..=6 are exposed as 0-based indices 0..6.
pub const SLOT_COUNT: usize = 6;

/// A boot keyboard carries at most six simultaneous non-modifier keys.
pub const MAX_KEYS: usize = 6;

/// Milliseconds since boot, wrapping. All deadlines use the wrap-safe
/// `reached` helper, matching the C++ firmware.
pub type Millis = u32;

/// True once `now` has reached `deadline`, using wrap-safe comparison.
#[inline]
pub fn reached(now: Millis, deadline: Millis) -> bool {
    (now.wrapping_sub(deadline) as i32) >= 0
}
