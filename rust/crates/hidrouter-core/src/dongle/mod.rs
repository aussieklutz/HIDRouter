//! Router <-> receiver link: framing, message layouts and replay rules.
//!
//! AES-CCM sealing itself lives in the radio layer; this module only defines
//! what is sealed. Frame on air:
//!
//! ```text
//! header, 12 bytes, authenticated but not encrypted:
//!   'H' 'R' version direction epoch(u32 LE) counter(u32 LE)
//! one encrypted message
//! 16-byte CCM tag
//! ```
//!
//! The CCM nonce is `direction | epoch | counter | 0 0 0 0`. Each receiver has
//! its own key, and each side never reuses `(epoch, counter)`.

pub mod link;
pub mod protocol;

pub use link::*;
pub use protocol::*;
