//! BLE report ordering (port of `router_core/report_scheduler.{hpp,cpp}`).

use crate::hid::{KeyboardState, MouseSample};

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ReportKind {
    #[default]
    Keyboard,
    Mouse,
    Consumer,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct OutgoingReport {
    pub kind: ReportKind,
    pub keyboard: KeyboardState,
    pub mouse: MouseSample,
    pub consumer: u16,
    /// When the oldest input folded into this report arrived.
    pub ingress_us: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SchedulerStats {
    pub keyboard_overwritten: u32,
    pub mouse_merged: u32,
    pub mouse_frames_overwritten: u32,
    pub mouse_deadline_sends: u32,
    pub max_depth: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct Item {
    seq: u32,
    report: OutgoingReport,
}

#[derive(Clone, Debug)]
struct Ring<const N: usize> {
    items: [Item; N],
    head: usize,
    size: usize,
}

impl<const N: usize> Default for Ring<N> {
    fn default() -> Self {
        Self {
            items: [Item::default(); N],
            head: 0,
            size: 0,
        }
    }
}

impl<const N: usize> Ring<N> {
    fn full(&self) -> bool {
        self.size == N
    }

    fn back_mut(&mut self) -> &mut Item {
        &mut self.items[(self.head + self.size - 1) % N]
    }

    fn push_back(&mut self, item: Item) {
        self.items[(self.head + self.size) % N] = item;
        self.size += 1;
    }

    fn push_front(&mut self, item: Item) {
        self.head = (self.head + N - 1) % N;
        self.items[self.head] = item;
        self.size += 1;
    }

    fn pop_front(&mut self) {
        self.head = (self.head + 1) % N;
        self.size -= 1;
    }
}

fn take(value: &mut i32, limit: i32) -> i32 {
    let taken = (*value).clamp(-limit, limit);
    *value -= taken;
    taken
}

/// Orders outgoing BLE reports and keeps latency bounded.
///
/// Keyboard and consumer state changes are queued in order and never dropped
/// (on overflow the newest state replaces the last queued one). Mouse motion is
/// accumulated into the newest frame; a button change starts a new frame.
/// Mouse motion that has waited `MOUSE_MAX_HOLD_US` jumps the queue. A token
/// bucket refilled per connection interval limits how much is handed to the
/// controller.
#[derive(Clone, Debug)]
pub struct ReportScheduler {
    keyboard: Ring<32>,
    consumer: Ring<8>,
    mouse: Ring<8>,
    next_seq: u32,
    interval_us: u32,
    requested_per_interval: u32,
    per_interval: u32,
    mouse_limit: i32,
    /// Tokens in units of 1/1000 of a report.
    tokens_milli: u32,
    last_refill_us: u32,
    stats: SchedulerStats,
}

pub const KEYBOARD_DEPTH: usize = 32;
pub const CONSUMER_DEPTH: usize = 8;
pub const MOUSE_DEPTH: usize = 8;
pub const MOUSE_MAX_HOLD_US: u32 = 16000;
pub const MIN_MOUSE_RATE_HZ: u32 = 60;

impl Default for ReportScheduler {
    fn default() -> Self {
        Self {
            keyboard: Ring::default(),
            consumer: Ring::default(),
            mouse: Ring::default(),
            next_seq: 1,
            interval_us: 15000,
            requested_per_interval: 3,
            per_interval: 3,
            mouse_limit: 32767,
            tokens_milli: 0,
            last_refill_us: 0,
            stats: SchedulerStats::default(),
        }
    }
}

impl ReportScheduler {
    pub fn reset(&mut self, now_us: u32) {
        self.keyboard = Ring::default();
        self.consumer = Ring::default();
        self.mouse = Ring::default();
        self.next_seq = 1;
        self.tokens_milli = self.per_interval * 1000;
        self.last_refill_us = now_us;
    }

    pub fn set_interval_us(&mut self, interval_us: u32) {
        self.interval_us = if interval_us == 0 { 15000 } else { interval_us };
        self.apply_budget();
    }

    pub fn set_reports_per_interval(&mut self, count: u32) {
        self.requested_per_interval = if count == 0 { 1 } else { count };
        self.apply_budget();
    }

    pub fn reports_per_interval(&self) -> u32 {
        self.per_interval
    }

    pub fn set_mouse_limit(&mut self, limit: i32) {
        self.mouse_limit = limit;
    }

    fn apply_budget(&mut self) {
        // Mouse frames needed per interval to sustain MIN_MOUSE_RATE_HZ, plus
        // one slot each for keyboard and consumer traffic in the same interval.
        let mouse_per_interval = (self.interval_us * MIN_MOUSE_RATE_HZ + 999_999) / 1_000_000;
        self.per_interval = self.requested_per_interval.max(mouse_per_interval + 2);
    }

    fn note_depth(&mut self) {
        self.stats.max_depth = self.stats.max_depth.max(self.depth() as u32);
    }

    pub fn push_keyboard(&mut self, state: KeyboardState, now_us: u32) {
        if self.keyboard.full() {
            self.keyboard.back_mut().report.keyboard = state;
            self.stats.keyboard_overwritten += 1;
            return;
        }
        let item = Item {
            seq: self.next_seq,
            report: OutgoingReport {
                kind: ReportKind::Keyboard,
                keyboard: state,
                ingress_us: now_us,
                ..Default::default()
            },
        };
        self.next_seq = self.next_seq.wrapping_add(1);
        self.keyboard.push_back(item);
        self.note_depth();
    }

    pub fn push_consumer(&mut self, usage: u16, now_us: u32) {
        if self.consumer.full() {
            self.consumer.back_mut().report.consumer = usage;
            return;
        }
        let item = Item {
            seq: self.next_seq,
            report: OutgoingReport {
                kind: ReportKind::Consumer,
                consumer: usage,
                ingress_us: now_us,
                ..Default::default()
            },
        };
        self.next_seq = self.next_seq.wrapping_add(1);
        self.consumer.push_back(item);
        self.note_depth();
    }

    pub fn push_mouse(&mut self, sample: MouseSample, now_us: u32) {
        if self.mouse.size > 0 && self.mouse.back_mut().report.mouse.buttons == sample.buttons {
            let frame = &mut self.mouse.back_mut().report.mouse;
            frame.x = frame.x.saturating_add(sample.x);
            frame.y = frame.y.saturating_add(sample.y);
            frame.wheel = frame.wheel.saturating_add(sample.wheel);
            frame.pan = frame.pan.saturating_add(sample.pan);
            self.stats.mouse_merged += 1;
            return;
        }
        if self.mouse.full() {
            let frame = &mut self.mouse.back_mut().report.mouse;
            frame.buttons = sample.buttons;
            frame.x = frame.x.saturating_add(sample.x);
            frame.y = frame.y.saturating_add(sample.y);
            frame.wheel = frame.wheel.saturating_add(sample.wheel);
            frame.pan = frame.pan.saturating_add(sample.pan);
            self.stats.mouse_frames_overwritten += 1;
            return;
        }
        let item = Item {
            seq: self.next_seq,
            report: OutgoingReport {
                kind: ReportKind::Mouse,
                mouse: sample,
                ingress_us: now_us,
                ..Default::default()
            },
        };
        self.next_seq = self.next_seq.wrapping_add(1);
        self.mouse.push_back(item);
        self.note_depth();
    }

    pub fn pending(&self) -> bool {
        self.depth() > 0
    }

    pub fn depth(&self) -> usize {
        self.keyboard.size + self.consumer.size + self.mouse.size
    }

    fn refill(&mut self, now_us: u32) {
        let elapsed = now_us.wrapping_sub(self.last_refill_us);
        self.last_refill_us = now_us;
        let gained = (elapsed as u64 * self.per_interval as u64 * 1000) / self.interval_us as u64;
        let capacity = self.per_interval as u64 * 2 * 1000;
        self.tokens_milli = ((self.tokens_milli as u64) + gained).min(capacity) as u32;
    }

    /// Pops the next report if a token is available.
    pub fn pop(&mut self, now_us: u32) -> Option<OutgoingReport> {
        self.refill(now_us);
        if !self.pending() || self.tokens_milli < 1000 {
            return None;
        }

        // Mouse motion that has waited MOUSE_MAX_HOLD_US goes first; otherwise
        // the oldest item across all three queues.
        let mut which: i32 = -1;
        let mut best: u32 = 0;
        if self.mouse.size > 0 {
            let head = &self.mouse.items[self.mouse.head];
            if head.report.mouse.has_motion()
                && now_us.wrapping_sub(head.report.ingress_us) >= MOUSE_MAX_HOLD_US
            {
                which = 2;
                best = head.seq;
                self.stats.mouse_deadline_sends += 1;
            }
        }
        if which < 0 {
            if self.keyboard.size > 0 {
                which = 0;
                best = self.keyboard.items[self.keyboard.head].seq;
            }
            if self.consumer.size > 0 {
                let s = self.consumer.items[self.consumer.head].seq;
                if which < 0 || (s.wrapping_sub(best) as i32) < 0 {
                    which = 1;
                    best = s;
                }
            }
            if self.mouse.size > 0 {
                let s = self.mouse.items[self.mouse.head].seq;
                if which < 0 {
                    which = 2;
                } else if (s.wrapping_sub(best) as i32) < 0 {
                    which = 2;
                }
            }
        }

        let out = match which {
            0 => {
                let item = self.keyboard.items[self.keyboard.head];
                self.keyboard.pop_front();
                item.report
            }
            1 => {
                let item = self.consumer.items[self.consumer.head];
                self.consumer.pop_front();
                item.report
            }
            2 => {
                let h = self.mouse.head;
                let mut rep = self.mouse.items[h].report;
                let rest = &mut self.mouse.items[h].report.mouse;
                rep.mouse.x = take(&mut rest.x, self.mouse_limit);
                rep.mouse.y = take(&mut rest.y, self.mouse_limit);
                rep.mouse.wheel = take(&mut rest.wheel, 127);
                rep.mouse.pan = take(&mut rest.pan, 127);
                // Keep the remainder of a large movement for the next report,
                // unless a newer frame exists (then fold it forward).
                if !self.mouse.items[h].report.mouse.has_motion() {
                    self.mouse.pop_front();
                } else if self.mouse.size > 1 {
                    let carry = self.mouse.items[h].report.mouse;
                    self.mouse.pop_front();
                    let nh = self.mouse.head;
                    let next = &mut self.mouse.items[nh].report.mouse;
                    next.x = next.x.saturating_add(carry.x);
                    next.y = next.y.saturating_add(carry.y);
                    next.wheel = next.wheel.saturating_add(carry.wheel);
                    next.pan = next.pan.saturating_add(carry.pan);
                }
                rep
            }
            _ => return None,
        };
        self.tokens_milli -= 1000;
        Some(out)
    }

    /// Returns a report that could not be sent (controller out of buffers) to
    /// the front of its queue and gives the token back.
    pub fn unpop(&mut self, report: &OutgoingReport) {
        let item = Item {
            seq: 0, // goes first
            report: *report,
        };
        match report.kind {
            ReportKind::Keyboard => {
                if !self.keyboard.full() {
                    self.keyboard.push_front(item);
                }
            }
            ReportKind::Consumer => {
                if !self.consumer.full() {
                    self.consumer.push_front(item);
                }
            }
            ReportKind::Mouse => {
                if self.mouse.size > 0
                    && self.mouse.items[self.mouse.head].report.mouse.buttons == report.mouse.buttons
                {
                    let head = &mut self.mouse.items[self.mouse.head].report.mouse;
                    head.x = head.x.saturating_add(report.mouse.x);
                    head.y = head.y.saturating_add(report.mouse.y);
                    head.wheel = head.wheel.saturating_add(report.mouse.wheel);
                    head.pan = head.pan.saturating_add(report.mouse.pan);
                } else if !self.mouse.full() {
                    self.mouse.push_front(item);
                }
            }
        }
        self.tokens_milli += 1000;
    }

    pub fn stats(&self) -> &SchedulerStats {
        &self.stats
    }
}
