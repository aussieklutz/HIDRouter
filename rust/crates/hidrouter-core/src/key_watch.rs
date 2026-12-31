//! Notices keyboard trouble (stuck and doubled keys) without saying which key.
//!
//! The last keys live only here, in memory; events carry a source, a duration
//! and nothing that reveals what was typed.

use crate::hid::KeyboardState;
use crate::reached;

const MAX_SOURCES: usize = 16;
/// Six keys and eight modifiers.
const MAX_HELD: usize = 14;
const MODIFIER_BASE: u8 = 0xE0;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum KeyEvent {
    /// The same key came back sooner after its release than a finger can.
    Repeat { gap_ms: u32 },
    /// Held for `LONG_HOLD_MS`: a game, or stuck. Once per hold.
    LongHold { ms: u32 },
    /// Such a hold ended by itself.
    LongHoldEnd { ms: u32 },
    /// The keyboard was unplugged with keys down, which is how a stuck key is
    /// usually cured. `quiet_ms`: since its last report.
    HeldAtUnplug { keys: u8, ms: u32, quiet_ms: u32 },
}

#[derive(Clone, Copy, Debug, Default)]
struct Held {
    key: u8,
    since_ms: u32,
    long: bool,
}

#[derive(Clone, Copy, Debug, Default)]
struct Source {
    held: [Held; MAX_HELD],
    released_key: u8,
    released_ms: u32,
    last_report_ms: u32,
}

#[derive(Clone, Debug)]
pub struct KeyWatch {
    sources: [Source; MAX_SOURCES],
}

impl Default for KeyWatch {
    fn default() -> Self {
        Self {
            sources: [Source::default(); MAX_SOURCES],
        }
    }
}

fn down(state: &KeyboardState, key: u8) -> bool {
    if key >= MODIFIER_BASE {
        state.modifiers & (1 << (key - MODIFIER_BASE)) != 0
    } else {
        state.contains(key)
    }
}

impl KeyWatch {
    pub const REPEAT_MS: u32 = 40;
    pub const LONG_HOLD_MS: u32 = 30000;

    /// A keyboard report (not a rollover one) from `source`.
    pub fn on_report(&mut self, source: u8, state: &KeyboardState, now_ms: u32) -> Option<KeyEvent> {
        let src = self.sources.get_mut(source as usize)?;
        src.last_report_ms = now_ms;
        let mut event = None;
        for held in src.held.iter_mut() {
            if held.key != 0 && !down(state, held.key) {
                if held.long {
                    event = Some(KeyEvent::LongHoldEnd {
                        ms: now_ms.wrapping_sub(held.since_ms),
                    });
                }
                src.released_key = held.key;
                src.released_ms = now_ms;
                *held = Held::default();
            }
        }
        let modifiers = (0..8u8).map(|bit| MODIFIER_BASE + bit).filter(|&key| down(state, key));
        for key in state.keys.iter().copied().filter(|&key| key != 0).chain(modifiers) {
            if src.held.iter().any(|held| held.key == key) {
                continue;
            }
            if key == src.released_key && !reached(now_ms, src.released_ms.wrapping_add(Self::REPEAT_MS)) {
                event = Some(KeyEvent::Repeat {
                    gap_ms: now_ms.wrapping_sub(src.released_ms),
                });
            }
            if let Some(free) = src.held.iter_mut().find(|held| held.key == 0) {
                *free = Held {
                    key,
                    since_ms: now_ms,
                    long: false,
                };
            }
        }
        event
    }

    pub fn on_removed(&mut self, source: u8, now_ms: u32) -> Option<KeyEvent> {
        let src = self.sources.get_mut(source as usize)?;
        let old = core::mem::take(src);
        let held = old.held.iter().filter(|held| held.key != 0);
        let ms = held.clone().map(|held| now_ms.wrapping_sub(held.since_ms)).max()?;
        Some(KeyEvent::HeldAtUnplug {
            keys: held.count() as u8,
            ms,
            quiet_ms: now_ms.wrapping_sub(old.last_report_ms),
        })
    }

    /// At most one per call; call it whenever the loop runs.
    pub fn tick(&mut self, now_ms: u32) -> Option<(u8, KeyEvent)> {
        for (index, src) in self.sources.iter_mut().enumerate() {
            for held in src.held.iter_mut() {
                if held.key != 0 && !held.long && reached(now_ms, held.since_ms.wrapping_add(Self::LONG_HOLD_MS)) {
                    held.long = true;
                    let ms = now_ms.wrapping_sub(held.since_ms);
                    return Some((index as u8, KeyEvent::LongHold { ms }));
                }
            }
        }
        None
    }
}
