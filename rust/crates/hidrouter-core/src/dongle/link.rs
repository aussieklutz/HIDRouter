//! Link policy for both ends (port of `router_core/dongle_link.{hpp,cpp}`).
//!
//! Pure logic: the firmware moves frames and USB reports; these types decide
//! what to send.

use crate::dongle::protocol::{StateMessage, StatusMessage};
use crate::hid::{KeyboardState, MouseSample};
use crate::reached;

const MOTION_CAP: i32 = 4 * 32767;

#[inline]
fn clamp_add(a: i32, b: i32) -> i32 {
    ((a as i64 + b as i64).clamp(-(MOTION_CAP as i64), MOTION_CAP as i64)) as i32
}

#[inline]
fn take(acc: &mut i32, limit: i32) -> i32 {
    let part = (*acc).clamp(-limit, limit);
    *acc -= part;
    part
}

/// Everything that can be held: keyboard, mouse buttons, consumer usage.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HeldState {
    pub keyboard: KeyboardState,
    pub buttons: u8,
    pub consumer: u16,
}

impl HeldState {
    pub fn empty(&self) -> bool {
        self.keyboard.empty() && self.buttons == 0 && self.consumer == 0
    }
}

/// Held-state transitions not yet delivered, oldest first. A tap is a press and
/// a release; keeping only the latest state would lose taps that start and end
/// while a frame is outstanding. When full, the newest entry is overwritten,
/// which merges the two most recent transitions.
#[derive(Clone, Debug)]
pub struct HeldQueue<const N: usize> {
    items: [HeldState; N],
    head: usize,
    count: usize,
}

impl<const N: usize> Default for HeldQueue<N> {
    fn default() -> Self {
        Self {
            items: [HeldState::default(); N],
            head: 0,
            count: 0,
        }
    }
}

impl<const N: usize> HeldQueue<N> {
    pub fn push(&mut self, state: HeldState) {
        if self.count == N {
            self.items[(self.head + N - 1) % N] = state;
            return;
        }
        self.items[(self.head + self.count) % N] = state;
        self.count += 1;
    }

    pub fn front(&self) -> &HeldState {
        &self.items[self.head]
    }

    pub fn pop(&mut self) {
        if self.count > 0 {
            self.head = (self.head + 1) % N;
            self.count -= 1;
        }
    }

    pub fn clear(&mut self) {
        self.head = 0;
        self.count = 0;
    }

    pub fn empty(&self) -> bool {
        self.count == 0
    }

    pub fn size(&self) -> usize {
        self.count
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SenderTiming {
    /// Resend state while anything is held.
    pub held_refresh_ms: u32,
    /// Heartbeat when nothing is held.
    pub idle_refresh_ms: u32,
    /// No send callback: treat the frame as lost. The radio can be busy for
    /// 50 ms; giving up sooner would send motion twice.
    pub ack_timeout_ms: u32,
    /// First retry after a lost frame, doubling.
    pub retry_ms: u32,
    pub max_retry_ms: u32,
    /// Retry spacing while the receiver dozes (< its 10 ms wake window).
    pub doze_retry_ms: u32,
    /// Heartbeat to a dozing, unselected receiver (it allows 10 s).
    pub doze_refresh_ms: u32,
    /// Nothing authenticated from the receiver.
    pub offline_after_ms: u32,
    /// Retry spacing to an offline, unselected receiver.
    pub offline_probe_ms: u32,
    /// Consecutive losses before stale motion is dropped.
    pub drop_motion_after: u8,
}

impl Default for SenderTiming {
    fn default() -> Self {
        Self {
            held_refresh_ms: 20,
            idle_refresh_ms: 1000,
            ack_timeout_ms: 250,
            retry_ms: 4,
            max_retry_ms: 250,
            doze_retry_ms: 9,
            doze_refresh_ms: 4000,
            offline_after_ms: 3000,
            offline_probe_ms: 5000,
            drop_motion_after: 8,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SenderStats {
    pub frames: u32,
    pub acked: u32,
    /// Radio reported no ACK, or no callback in time.
    pub lost: u32,
    pub ack_timeouts: u32,
    pub motion_dropped: u32,
    pub statuses: u32,
}

/// Router side, one per bound receiver.
///
/// At most one frame is in flight. Motion arriving meanwhile is folded into the
/// next frame; held-state changes are queued and sent in order, each until
/// acknowledged, so a quick tap survives a busy or lossy link.
///
/// A receiver that has gone quiet is offline, whatever its last status said:
/// retries back off, to one every few seconds when it is not selected. It sends
/// a status every second once it is back, and that ends the back-off.
#[derive(Clone, Debug)]
pub struct DongleSender {
    timing: SenderTiming,
    selected: bool,
    peer_epoch: u32,
    slot: u8,
    color: u8,
    tx_dbm: u8,
    held: HeldState,
    queue: HeldQueue<128>,
    in_flight_queued: bool,
    dx: i32,
    dy: i32,
    wheel: i32,
    pan: i32,

    dirty: bool,
    important: bool,
    in_flight_important: bool,
    in_flight: bool,
    in_flight_msg: StateMessage,
    in_flight_since_ms: u32,
    last_frame_ms: u32,
    sent_any: bool,
    retry_at_ms: u32,
    retry_wait: bool,
    consecutive_losses: u8,

    has_status: bool,
    status: StatusMessage,
    last_status_ms: u32,
    heard_any: bool,
    last_heard_ms: u32,
    background: bool,
    stats: SenderStats,
}

impl Default for DongleSender {
    fn default() -> Self {
        Self {
            timing: SenderTiming::default(),
            selected: false,
            peer_epoch: 0,
            slot: 0,
            color: 0xFF,
            tx_dbm: 0,
            held: HeldState::default(),
            queue: HeldQueue::default(),
            in_flight_queued: false,
            dx: 0,
            dy: 0,
            wheel: 0,
            pan: 0,
            dirty: true,
            important: true,
            in_flight_important: false,
            in_flight: false,
            in_flight_msg: StateMessage::default(),
            in_flight_since_ms: 0,
            last_frame_ms: 0,
            sent_any: false,
            retry_at_ms: 0,
            retry_wait: false,
            consecutive_losses: 0,
            has_status: false,
            status: StatusMessage::default(),
            last_status_ms: 0,
            heard_any: false,
            last_heard_ms: 0,
            background: false,
            stats: SenderStats::default(),
        }
    }
}

impl DongleSender {
    pub fn new(timing: SenderTiming) -> Self {
        Self {
            timing,
            ..Default::default()
        }
    }

    pub fn reset(&mut self) {
        let timing = self.timing;
        *self = Self::new(timing);
    }

    pub fn set_selected(&mut self, selected: bool) {
        if self.selected == selected {
            return;
        }
        self.selected = selected;
        self.retry_wait = false; // an offline receiver may be backing off for seconds
        self.consecutive_losses = 0;
        self.release_all();
    }

    pub fn selected(&self) -> bool {
        self.selected
    }

    pub fn set_keyboard(&mut self, keyboard: KeyboardState) {
        if self.selected && keyboard != self.held.keyboard {
            self.held.keyboard = keyboard;
            self.queue.push(self.held);
            self.dirty = true;
            self.important = true;
        }
    }

    pub fn set_buttons(&mut self, buttons: u8) {
        if self.selected && buttons != self.held.buttons {
            self.held.buttons = buttons;
            self.queue.push(self.held);
            self.dirty = true;
            self.important = true;
        }
    }

    pub fn set_consumer(&mut self, consumer: u16) {
        if self.selected && consumer != self.held.consumer {
            self.held.consumer = consumer;
            self.queue.push(self.held);
            self.dirty = true;
            self.important = true;
        }
    }

    pub fn add_motion(&mut self, sample: &MouseSample) {
        if !self.selected {
            return;
        }
        self.dx = clamp_add(self.dx, sample.x);
        self.dy = clamp_add(self.dy, sample.y);
        self.wheel = clamp_add(self.wheel, sample.wheel);
        self.pan = clamp_add(self.pan, sample.pan);
    }

    pub fn release_all(&mut self) {
        self.held = HeldState::default();
        self.queue.clear();
        self.in_flight_queued = false;
        self.drop_motion();
        self.dirty = true;
        self.important = true;
        // A frame already in flight may still carry motion; it is not added back.
        self.in_flight_msg.dx = 0;
        self.in_flight_msg.dy = 0;
        self.in_flight_msg.wheel = 0;
        self.in_flight_msg.pan = 0;
    }

    pub fn set_peer_epoch(&mut self, epoch: u32) {
        if epoch != self.peer_epoch {
            self.peer_epoch = epoch;
            self.dirty = true;
            self.important = true;
        }
    }

    pub fn peer_epoch(&self) -> u32 {
        self.peer_epoch
    }

    pub fn set_identity(&mut self, slot: u8, color: u8) {
        if slot != self.slot || color != self.color {
            self.slot = slot;
            self.color = color;
            self.dirty = true;
            self.important = true;
        }
    }

    pub fn set_tx_dbm(&mut self, dbm: u8) {
        if dbm != self.tx_dbm {
            self.tx_dbm = dbm;
            self.dirty = true;
            self.important = true;
        }
    }

    fn motion_pending(&self) -> bool {
        self.dx != 0 || self.dy != 0 || self.wheel != 0 || self.pan != 0
    }

    fn drop_motion(&mut self) {
        self.dx = 0;
        self.dy = 0;
        self.wheel = 0;
        self.pan = 0;
    }

    /// The next frame to send, if one is due. The caller must report the radio's
    /// result with [`DongleSender::on_send_result`].
    pub fn poll(&mut self, now_ms: u32) -> Option<StateMessage> {
        if self.in_flight {
            if !reached(now_ms, self.in_flight_since_ms.wrapping_add(self.timing.ack_timeout_ms)) {
                return None;
            }
            self.stats.ack_timeouts += 1;
            self.lost(now_ms);
        }
        if self.retry_wait && !reached(now_ms, self.retry_at_ms) {
            return None;
        }
        if self.held_back(now_ms) {
            return None;
        }
        let refresh = if self.held() {
            self.timing.held_refresh_ms
        } else if !self.selected && self.peer_dozing() {
            self.timing.doze_refresh_ms
        } else {
            self.timing.idle_refresh_ms
        };
        let due = self.dirty
            || !self.queue.empty()
            || self.motion_pending()
            || !self.sent_any
            || reached(now_ms, self.last_frame_ms.wrapping_add(refresh));
        if !due {
            return None;
        }
        let mut msg = StateMessage {
            selected: self.selected,
            echo_epoch: self.peer_epoch,
            slot: self.slot,
            color: self.color,
            tx_dbm: self.tx_dbm,
            ..Default::default()
        };
        self.in_flight_queued = !self.queue.empty();
        let state = if self.in_flight_queued {
            *self.queue.front()
        } else {
            self.held
        };
        msg.keyboard = state.keyboard;
        msg.buttons = state.buttons;
        msg.consumer = state.consumer;
        msg.dx = take(&mut self.dx, 32767) as i16;
        msg.dy = take(&mut self.dy, 32767) as i16;
        msg.wheel = take(&mut self.wheel, 127) as i8;
        msg.pan = take(&mut self.pan, 127) as i8;

        self.in_flight = true;
        self.in_flight_important = self.important || self.in_flight_queued || msg.has_motion();
        self.important = false;
        self.in_flight_msg = msg;
        self.in_flight_since_ms = now_ms;
        self.last_frame_ms = now_ms;
        self.sent_any = true;
        self.dirty = false;
        self.retry_wait = false;
        self.stats.frames += 1;
        Some(msg)
    }

    pub fn on_send_result(&mut self, delivered: bool, now_ms: u32) {
        if !self.in_flight {
            return; // late result for a frame already written off
        }
        if !delivered {
            self.lost(now_ms);
            return;
        }
        self.in_flight = false;
        self.consecutive_losses = 0;
        self.stats.acked += 1;
        if self.in_flight_queued {
            self.queue.pop();
            self.in_flight_queued = false;
        }
    }

    fn lost(&mut self, now_ms: u32) {
        self.in_flight = false;
        self.stats.lost += 1;
        self.important = self.important || self.in_flight_important;
        if self.peer_dozing() && self.heard(now_ms) {
            // Asleep between wake windows, not out of range: keep everything and
            // try again before its window closes.
            self.dx = clamp_add(self.dx, self.in_flight_msg.dx as i32);
            self.dy = clamp_add(self.dy, self.in_flight_msg.dy as i32);
            self.wheel = clamp_add(self.wheel, self.in_flight_msg.wheel as i32);
            self.pan = clamp_add(self.pan, self.in_flight_msg.pan as i32);
            self.dirty = true;
            self.retry_at_ms = now_ms.wrapping_add(self.timing.doze_retry_ms);
            self.retry_wait = true;
            return;
        }
        self.consecutive_losses = self.consecutive_losses.saturating_add(1);
        if self.consecutive_losses >= self.timing.drop_motion_after {
            if self.motion_pending() || self.in_flight_msg.has_motion() {
                self.stats.motion_dropped += 1;
            }
            self.drop_motion();
        } else {
            self.dx = clamp_add(self.dx, self.in_flight_msg.dx as i32);
            self.dy = clamp_add(self.dy, self.in_flight_msg.dy as i32);
            self.wheel = clamp_add(self.wheel, self.in_flight_msg.wheel as i32);
            self.pan = clamp_add(self.pan, self.in_flight_msg.pan as i32);
        }
        self.dirty = true;
        let shift = (self.consecutive_losses.saturating_sub(1)).min(12) as u32;
        let longest = if !self.selected && !self.heard(now_ms) {
            self.timing.offline_probe_ms
        } else {
            self.timing.max_retry_ms
        };
        let backoff = self
            .timing
            .retry_ms
            .checked_shl(shift)
            .unwrap_or(u32::MAX)
            .min(longest);
        self.retry_at_ms = now_ms.wrapping_add(backoff);
        self.retry_wait = true;
    }

    fn heard(&self, now_ms: u32) -> bool {
        self.heard_any
            && !reached(now_ms, self.last_heard_ms.wrapping_add(self.timing.offline_after_ms))
    }

    /// Any authenticated frame arrived, even one whose status is not usable yet.
    pub fn note_heard(&mut self, now_ms: u32) {
        if !self.heard(now_ms) {
            // It is back: stop backing off.
            self.retry_wait = false;
            self.consecutive_losses = 0;
        }
        self.heard_any = true;
        self.last_heard_ms = now_ms;
    }

    /// Another slot is in active use. A frame nobody answers can keep the radio
    /// busy for 60 ms, so meanwhile a receiver that is offline is not called at
    /// all, nor a dozing one with a mere heartbeat. Both announce themselves.
    /// Other content for a receiver we hear does not wait.
    pub fn set_background(&mut self, background: bool) {
        self.background = background;
    }

    fn held_back(&self, now_ms: u32) -> bool {
        self.background
            && !self.selected
            && (!self.heard(now_ms) || (self.peer_dozing() && !self.urgent()))
    }

    pub fn on_status(&mut self, status: StatusMessage, now_ms: u32) {
        self.status = status;
        self.has_status = true;
        self.last_status_ms = now_ms;
        self.note_heard(now_ms);
        self.stats.statuses += 1;
    }

    pub fn online(&self, now_ms: u32) -> bool {
        self.has_status
            && !reached(now_ms, self.last_status_ms.wrapping_add(self.timing.offline_after_ms))
    }

    pub fn has_status(&self) -> bool {
        self.has_status
    }

    pub fn status(&self) -> &StatusMessage {
        &self.status
    }

    pub fn last_status_ms(&self) -> u32 {
        self.last_status_ms
    }

    pub fn in_flight(&self) -> bool {
        self.in_flight
    }

    pub fn peer_dozing(&self) -> bool {
        self.has_status && self.status.dozing
    }

    /// Something beyond a heartbeat is waiting: input, a release, a selection
    /// or identity change. A dozing peer's heartbeats can wait; this cannot.
    pub fn urgent(&self) -> bool {
        self.important || !self.queue.empty() || self.motion_pending()
    }

    pub fn held(&self) -> bool {
        !self.held.empty()
    }

    pub fn queued(&self) -> usize {
        self.queue.size()
    }

    pub fn stats(&self) -> &SenderStats {
        &self.stats
    }

    pub fn next_deadline_ms(&self, now_ms: u32) -> u32 {
        fn until(now: u32, deadline: u32) -> u32 {
            let delta = now.wrapping_sub(deadline) as i32;
            if delta >= 0 {
                0
            } else {
                delta.unsigned_abs()
            }
        }
        if self.in_flight {
            return until(
                now_ms,
                self.in_flight_since_ms.wrapping_add(self.timing.ack_timeout_ms),
            );
        }
        if self.retry_wait && !reached(now_ms, self.retry_at_ms) {
            return until(now_ms, self.retry_at_ms);
        }
        if self.held_back(now_ms) {
            return self.timing.offline_after_ms; // until it is heard, or the active slot goes quiet
        }
        if self.dirty || !self.queue.empty() || self.motion_pending() || !self.sent_any {
            return 0;
        }
        let refresh = if self.held() {
            self.timing.held_refresh_ms
        } else if !self.selected && self.peer_dozing() {
            self.timing.doze_refresh_ms
        } else {
            self.timing.idle_refresh_ms
        };
        until(now_ms, self.last_frame_ms.wrapping_add(refresh))
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ReceiverTiming {
    /// Release everything if refreshes stop.
    pub hold_timeout_ms: u32,
    pub status_interval_ms: u32,
    pub status_min_gap_ms: u32,
    pub router_lost_ms: u32,
    /// The router may hold back a dozing receiver's heartbeats.
    pub router_lost_dozing_ms: u32,
    /// Not needed for this long: let the radio sleep.
    pub doze_after_ms: u32,
    /// Selected, but no input for this long: doze too.
    pub idle_doze_ms: u32,
}

impl Default for ReceiverTiming {
    fn default() -> Self {
        Self {
            hold_timeout_ms: 150,
            status_interval_ms: 1000,
            status_min_gap_ms: 10,
            router_lost_ms: 3000,
            router_lost_dozing_ms: 10000,
            doze_after_ms: 2000,
            idle_doze_ms: 300000,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MouseOut {
    pub buttons: u8,
    pub x: i16,
    pub y: i16,
    pub wheel: i8,
    pub pan: i8,
}

/// Receiver side. Turns state frames into USB reports and owns the failsafe:
/// with the computer on a wired USB port, the receiver is the only place that
/// can guarantee a held key is released when the router goes quiet.
#[derive(Clone, Debug)]
pub struct ReceiverCore {
    timing: ReceiverTiming,
    epoch: u32,
    router_epoch: u32,
    selected: bool,
    slot: u8,
    color: u8,
    tx_dbm: u8,
    heard: bool,
    last_state_ms: u32,

    held: HeldState,
    out: HeldQueue<16>,
    dx: i32,
    dy: i32,
    wheel: i32,
    pan: i32,

    sent: HeldState,
    wake_request: bool,
    hold_releases: u16,

    status: StatusMessage,
    status_dirty: bool,
    status_sent_any: bool,
    last_status_ms: u32,
    engaged_ms: u32,
    activity_ms: u32,
}

impl Default for ReceiverCore {
    fn default() -> Self {
        Self {
            timing: ReceiverTiming::default(),
            epoch: 0,
            router_epoch: 0,
            selected: false,
            slot: 0,
            color: 0xFF,
            tx_dbm: 0,
            heard: false,
            last_state_ms: 0,
            held: HeldState::default(),
            out: HeldQueue::default(),
            dx: 0,
            dy: 0,
            wheel: 0,
            pan: 0,
            sent: HeldState::default(),
            wake_request: false,
            hold_releases: 0,
            status: StatusMessage::default(),
            status_dirty: true,
            status_sent_any: false,
            last_status_ms: 0,
            engaged_ms: 0,
            activity_ms: 0,
        }
    }
}

impl ReceiverCore {
    pub fn new(timing: ReceiverTiming) -> Self {
        Self {
            timing,
            ..Default::default()
        }
    }

    pub fn reset(&mut self) {
        let timing = self.timing;
        let releases = self.hold_releases;
        let epoch = self.epoch;
        let dozing = self.status.dozing;
        let sent = self.sent;
        *self = Self::new(timing);
        self.hold_releases = releases;
        self.epoch = epoch;
        self.sent = sent;
        self.status.dozing = dozing;
    }

    /// This receiver's epoch (persisted boot counter). State frames must echo it.
    pub fn set_epoch(&mut self, epoch: u32) {
        self.epoch = epoch;
    }

    /// From every authenticated router frame; echoed in status messages.
    pub fn note_router_epoch(&mut self, epoch: u32) {
        if epoch != self.router_epoch {
            self.router_epoch = epoch;
            self.status_dirty = true;
        }
    }

    /// False when the frame does not echo our epoch (stale or replayed).
    pub fn on_state(&mut self, state: &StateMessage, now_ms: u32) -> bool {
        if state.echo_epoch != self.epoch {
            return false;
        }
        self.heard = true;
        self.last_state_ms = now_ms;
        let was_selected = self.selected;
        self.selected = state.selected;
        if state.slot != 0 {
            self.slot = state.slot;
            self.color = state.color;
        }
        if state.tx_dbm != 0 {
            self.tx_dbm = state.tx_dbm;
        }
        if !state.selected {
            // Only the active slot's receiver may hold anything.
            self.release();
            return true;
        }
        for key in state.keyboard.keys {
            if key != 0 && !self.held.keyboard.contains(key) {
                self.wake_request = true;
            }
        }
        if (state.buttons & !self.held.buttons) != 0 {
            self.wake_request = true;
        }
        let next = HeldState {
            keyboard: state.keyboard,
            buttons: state.buttons,
            consumer: state.consumer,
        };
        if !was_selected || next != self.held || state.has_motion() {
            self.activity_ms = now_ms; // someone is using this computer: stay awake
        }
        if next != self.held {
            self.held = next;
            self.out.push(self.held);
            self.advance();
        }
        self.dx = clamp_add(self.dx, state.dx as i32);
        self.dy = clamp_add(self.dy, state.dy as i32);
        self.wheel = clamp_add(self.wheel, state.wheel as i32);
        self.pan = clamp_add(self.pan, state.pan as i32);
        true
    }

    pub fn tick(&mut self, now_ms: u32) {
        if self.engaged(now_ms) {
            self.engaged_ms = now_ms;
        }
        let anything = self.held()
            || self.dx != 0
            || self.dy != 0
            || self.wheel != 0
            || self.pan != 0;
        if anything && reached(now_ms, self.last_state_ms.wrapping_add(self.timing.hold_timeout_ms)) {
            self.release();
            self.hold_releases = self.hold_releases.wrapping_add(1);
            self.status_dirty = true;
        }
    }

    pub fn selected(&self) -> bool {
        self.selected
    }

    pub fn slot(&self) -> u8 {
        self.slot
    }

    pub fn color(&self) -> u8 {
        self.color
    }

    pub fn tx_dbm(&self) -> u8 {
        self.tx_dbm
    }

    /// Reported to the router in every status: temperature and power in use.
    pub fn set_radio_info(&mut self, temp_c: i8, tx_dbm: u8) {
        if self.status.tx_dbm != tx_dbm {
            self.status_dirty = true; // the router shows it; let it know promptly
        }
        self.status.temp_c = temp_c;
        self.status.tx_dbm = tx_dbm;
    }

    pub fn router_online(&self, now_ms: u32) -> bool {
        let lost_ms = if self.status.dozing {
            self.timing.router_lost_dozing_ms
        } else {
            self.timing.router_lost_ms
        };
        self.heard && !reached(now_ms, self.last_state_ms.wrapping_add(lost_ms))
    }

    pub fn hold_releases(&self) -> u16 {
        self.hold_releases
    }

    pub fn next_deadline_ms(&self, now_ms: u32) -> u32 {
        let mut wait = self.timing.status_interval_ms;
        let mut consider = |deadline: u32| {
            let delta = now_ms.wrapping_sub(deadline) as i32;
            let until = if delta >= 0 { 0 } else { delta.unsigned_abs() };
            wait = wait.min(until);
        };
        if self.held() || self.dx != 0 || self.dy != 0 || self.wheel != 0 || self.pan != 0 {
            consider(self.last_state_ms.wrapping_add(self.timing.hold_timeout_ms));
        }
        let status_gap = if self.status_dirty {
            self.timing.status_min_gap_ms
        } else {
            self.timing.status_interval_ms
        };
        consider(self.last_status_ms.wrapping_add(status_gap));
        wait
    }

    fn held(&self) -> bool {
        !self.held.empty()
    }

    fn target(&self) -> &HeldState {
        if self.out.empty() {
            &self.held
        } else {
            self.out.front()
        }
    }

    fn advance(&mut self) {
        while !self.out.empty() && self.out.front() == &self.sent {
            self.out.pop();
        }
    }

    fn release(&mut self) {
        self.held = HeldState::default();
        self.out.clear();
        self.dx = 0;
        self.dy = 0;
        self.wheel = 0;
        self.pan = 0;
    }

    pub fn pending_keyboard(&self) -> Option<KeyboardState> {
        if self.target().keyboard == self.sent.keyboard {
            None
        } else {
            Some(self.target().keyboard)
        }
    }

    pub fn keyboard_sent(&mut self, sent: KeyboardState) {
        self.sent.keyboard = sent;
        self.advance();
    }

    pub fn pending_mouse(&self, limit: i32) -> Option<MouseOut> {
        let buttons = self.target().buttons;
        if buttons == self.sent.buttons && self.dx == 0 && self.dy == 0 && self.wheel == 0 && self.pan == 0 {
            return None;
        }
        Some(MouseOut {
            buttons,
            x: self.dx.clamp(-limit, limit) as i16,
            y: self.dy.clamp(-limit, limit) as i16,
            wheel: self.wheel.clamp(-127, 127) as i8,
            pan: self.pan.clamp(-127, 127) as i8,
        })
    }

    pub fn mouse_sent(&mut self, sent: &MouseOut) {
        self.sent.buttons = sent.buttons;
        self.dx -= sent.x as i32;
        self.dy -= sent.y as i32;
        self.wheel -= sent.wheel as i32;
        self.pan -= sent.pan as i32;
        self.advance();
    }

    pub fn pending_consumer(&self) -> Option<u16> {
        if self.target().consumer == self.sent.consumer {
            None
        } else {
            Some(self.target().consumer)
        }
    }

    pub fn consumer_sent(&mut self, sent: u16) {
        self.sent.consumer = sent;
        self.advance();
    }

    /// True once per new key or button press. Lets a suspended computer be woken
    /// by a deliberate press, not by the mouse being nudged.
    pub fn take_wake_request(&mut self) -> bool {
        let wake = self.wake_request;
        self.wake_request = false;
        wake
    }

    pub fn set_usb(&mut self, leds: u8, mounted: bool, suspended: bool, remote_wakeup: bool) {
        if self.status.leds != leds
            || self.status.usb_mounted != mounted
            || self.status.usb_suspended != suspended
            || self.status.remote_wakeup != remote_wakeup
        {
            self.status.leds = leds;
            self.status.usb_mounted = mounted;
            self.status.usb_suspended = suspended;
            self.status.remote_wakeup = remote_wakeup;
            self.status_dirty = true;
        }
    }

    pub fn poll_status(&mut self, now_ms: u32) -> Option<StatusMessage> {
        let due = !self.status_sent_any
            || (self.status_dirty
                && reached(
                    now_ms,
                    self.last_status_ms.wrapping_add(self.timing.status_min_gap_ms),
                ))
            || reached(
                now_ms,
                self.last_status_ms.wrapping_add(self.timing.status_interval_ms),
            );
        if !due {
            return None;
        }
        self.status.hold_releases = self.hold_releases;
        self.status.echo_epoch = self.router_epoch;
        let out = self.status;
        self.status_dirty = false;
        self.status_sent_any = true;
        self.last_status_ms = now_ms;
        Some(out)
    }

    /// Power: the receiver is engaged while it is selected by a router it hears,
    /// plugged into an awake computer, and has had input within `idle_doze_ms`;
    /// and while it still has something to hand to USB.
    pub fn wants_doze(&self, now_ms: u32) -> bool {
        !self.engaged(now_ms)
            && reached(now_ms, self.engaged_ms.wrapping_add(self.timing.doze_after_ms))
    }

    fn engaged(&self, now_ms: u32) -> bool {
        if self.held()
            || !self.out.empty()
            || self.dx != 0
            || self.dy != 0
            || self.wheel != 0
            || self.pan != 0
            || self.held != self.sent
        {
            return true; // still something to hand to USB
        }
        self.selected
            && self.router_online(now_ms)
            && self.status.usb_mounted
            && !self.status.usb_suspended
            && !reached(now_ms, self.activity_ms.wrapping_add(self.timing.idle_doze_ms))
    }

    pub fn set_dozing(&mut self, dozing: bool) {
        if self.status.dozing != dozing {
            self.status.dozing = dozing;
            self.status_dirty = true; // the router changes its retry spacing on this
        }
    }

    pub fn dozing(&self) -> bool {
        self.status.dozing
    }
}
