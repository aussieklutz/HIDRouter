//! Slot transition authority (port of `router_core/link_controller.{hpp,cpp}`).
//!
//! Pure logic: it consumes BLE and user events and emits actions; the router
//! task executes them. The identity only changes in `Idle`; a connection is
//! never dropped without first releasing inputs; the latest requested slot wins.

use crate::reached;
use crate::SLOT_COUNT;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum LinkPhase {
    #[default]
    StackDown,
    Idle,
    Advertising,
    Connected,
    /// All-released reports sent, waiting for them to drain.
    Releasing,
    /// Terminate issued, waiting for the DISCONNECT event.
    Disconnecting,
    /// Short quiet period before the identity may change.
    Cooldown,
}

pub fn link_phase_name(phase: LinkPhase) -> &'static str {
    match phase {
        LinkPhase::StackDown => "stack_down",
        LinkPhase::Idle => "idle",
        LinkPhase::Advertising => "advertising",
        LinkPhase::Connected => "connected",
        LinkPhase::Releasing => "releasing",
        LinkPhase::Disconnecting => "disconnecting",
        LinkPhase::Cooldown => "cooldown",
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum LinkActionType {
    #[default]
    ApplyIdentity,
    StartAdvertising,
    StopAdvertising,
    ReleaseInputs,
    Terminate,
    ClearSlot,
    MaskInputs,
    PersistActiveSlot,
    PairingWindow,
    PasskeyCapture,
    RequestConnParams,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum DropReason {
    #[default]
    None,
    SlotChanged,
    SlotCleared,
    PairingRequested,
    PairingExpired,
    PairingFailed,
    NotEncrypted,
    EncryptionFailed,
}

pub fn drop_reason_name(reason: DropReason) -> &'static str {
    match reason {
        DropReason::None => "none",
        DropReason::SlotChanged => "slot_changed",
        DropReason::SlotCleared => "slot_cleared",
        DropReason::PairingRequested => "pairing_requested",
        DropReason::PairingExpired => "pairing_expired",
        DropReason::PairingFailed => "pairing_failed",
        DropReason::NotEncrypted => "not_encrypted",
        DropReason::EncryptionFailed => "encryption_failed",
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LinkAction {
    pub typ: LinkActionType,
    pub slot: i32,
    pub pairing: bool,
    pub fast: bool,
    pub enabled: bool,
    pub conn_handle: u16,
    pub reason: DropReason,
}

impl Default for LinkAction {
    fn default() -> Self {
        Self {
            typ: LinkActionType::ApplyIdentity,
            slot: -1,
            pairing: false,
            fast: false,
            enabled: false,
            conn_handle: 0,
            reason: DropReason::None,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LinkTiming {
    /// Button/Scroll Lock cycling.
    pub settle_ms: u32,
    /// Drain release reports before terminate.
    pub release_ms: u32,
    pub disconnect_watchdog_ms: u32,
    pub cooldown_ms: u32,
    pub pairing_window_ms: u32,
    pub unencrypted_kick_ms: u32,
    pub fast_advertising_ms: u32,
    pub conn_params_delay_ms: u32,
}

impl Default for LinkTiming {
    fn default() -> Self {
        Self {
            settle_ms: 500,
            release_ms: 60,
            disconnect_watchdog_ms: 3000,
            cooldown_ms: 250,
            pairing_window_ms: 120000,
            unencrypted_kick_ms: 10000,
            fast_advertising_ms: 30000,
            conn_params_delay_ms: 2000,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LinkSnapshot {
    pub phase: LinkPhase,
    pub active_slot: i32,
    pub ui_slot: i32,
    pub applied_slot: i32,
    pub adv_slot: i32,
    pub adv_pairing: bool,
    pub adv_fast: bool,
    pub conn_slot: i32,
    pub conn_handle: u16,
    pub conn_pairing_session: bool,
    pub conn_encrypted: bool,
    pub pairing_slot: i32,
    pub pairing_remaining_ms: u32,
    pub last_drop: DropReason,
    pub active_receiver: bool,
}

impl Default for LinkSnapshot {
    fn default() -> Self {
        Self {
            phase: LinkPhase::StackDown,
            active_slot: 0,
            ui_slot: 0,
            applied_slot: -1,
            adv_slot: -1,
            adv_pairing: false,
            adv_fast: false,
            conn_slot: -1,
            conn_handle: 0,
            conn_pairing_session: false,
            conn_encrypted: false,
            pairing_slot: -1,
            pairing_remaining_ms: 0,
            last_drop: DropReason::None,
            active_receiver: false,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct DesiredAdvertising {
    wanted: bool,
    slot: i32,
    pairing: bool,
}

const ACTION_DEPTH: usize = 32;

/// The single authority for slot transitions.
#[derive(Clone, Debug)]
pub struct LinkController {
    timing: LinkTiming,
    phase: LinkPhase,
    paired: [bool; SLOT_COUNT],
    receiver: [bool; SLOT_COUNT],

    active_slot: i32,
    ui_slot: i32,
    commit_pending: bool,
    commit_at_ms: u32,
    applied_slot: i32,

    adv_slot: i32,
    adv_pairing: bool,
    adv_fast: bool,
    adv_started_ms: u32,

    conn_handle: u16,
    conn_slot: i32,
    conn_pairing_session: bool,
    conn_encrypted: bool,
    conn_failed: bool,
    conn_encryption_failed: bool,
    conn_params_requested: bool,
    passkey_capture: bool,
    conn_since_ms: u32,
    encrypted_since_ms: u32,

    pairing_slot: i32,
    pairing_deadline_ms: u32,
    pending_clear: i32,

    phase_deadline_ms: u32,
    last_drop: DropReason,

    actions: [LinkAction; ACTION_DEPTH],
    action_head: usize,
    action_count: usize,
}

impl Default for LinkController {
    fn default() -> Self {
        Self {
            timing: LinkTiming::default(),
            phase: LinkPhase::StackDown,
            paired: [false; SLOT_COUNT],
            receiver: [false; SLOT_COUNT],
            active_slot: 0,
            ui_slot: 0,
            commit_pending: false,
            commit_at_ms: 0,
            applied_slot: -1,
            adv_slot: -1,
            adv_pairing: false,
            adv_fast: false,
            adv_started_ms: 0,
            conn_handle: 0,
            conn_slot: -1,
            conn_pairing_session: false,
            conn_encrypted: false,
            conn_failed: false,
            conn_encryption_failed: false,
            conn_params_requested: false,
            passkey_capture: false,
            conn_since_ms: 0,
            encrypted_since_ms: 0,
            pairing_slot: -1,
            pairing_deadline_ms: 0,
            pending_clear: -1,
            phase_deadline_ms: 0,
            last_drop: DropReason::None,
            actions: [LinkAction::default(); ACTION_DEPTH],
            action_head: 0,
            action_count: 0,
        }
    }
}

fn valid_slot(slot: i32) -> bool {
    (0..SLOT_COUNT as i32).contains(&slot)
}

fn remap(slot: i32, a: i32, b: i32) -> i32 {
    if slot == a {
        b
    } else if slot == b {
        a
    } else {
        slot
    }
}

impl LinkController {
    pub fn new(timing: LinkTiming) -> Self {
        Self {
            timing,
            ..Default::default()
        }
    }

    pub fn set_timing(&mut self, timing: LinkTiming) {
        self.timing = timing;
    }

    pub fn timing(&self) -> &LinkTiming {
        &self.timing
    }

    /// Initial state from persistence, before the stack is up.
    pub fn restore(&mut self, active_slot: i32, paired: [bool; SLOT_COUNT], receivers: [bool; SLOT_COUNT]) {
        self.active_slot = if valid_slot(active_slot) { active_slot } else { 0 };
        self.ui_slot = self.active_slot;
        self.paired = paired;
        self.receiver = receivers;
    }

    pub fn set_slot_paired(&mut self, slot: i32, paired: bool) {
        if valid_slot(slot) {
            self.paired[slot as usize] = paired;
        }
    }

    pub fn slot_paired(&self, slot: i32) -> bool {
        valid_slot(slot) && self.paired[slot as usize]
    }

    /// A slot with a bound receiver never advertises; its traffic goes over
    /// ESP-NOW. Clearing or re-pairing the slot unbinds the receiver.
    pub fn set_slot_receiver(&mut self, slot: i32, bound: bool) {
        if valid_slot(slot) {
            self.receiver[slot as usize] = bound;
        }
    }

    pub fn slot_receiver(&self, slot: i32) -> bool {
        valid_slot(slot) && self.receiver[slot as usize]
    }

    pub fn slot_occupied(&self, slot: i32) -> bool {
        self.slot_paired(slot) || self.slot_receiver(slot)
    }

    /// The slot store exchanged two records: renumber everything that refers to
    /// them.
    pub fn swap_slots(&mut self, a: i32, b: i32) {
        if !valid_slot(a) || !valid_slot(b) || a == b {
            return;
        }
        self.paired.swap(a as usize, b as usize);
        self.receiver.swap(a as usize, b as usize);
        self.active_slot = remap(self.active_slot, a, b);
        self.ui_slot = remap(self.ui_slot, a, b);
        self.applied_slot = remap(self.applied_slot, a, b);
        self.adv_slot = remap(self.adv_slot, a, b);
        self.conn_slot = remap(self.conn_slot, a, b);
        self.pairing_slot = remap(self.pairing_slot, a, b);
        self.pending_clear = remap(self.pending_clear, a, b);
    }

    pub fn on_stack_ready(&mut self, now_ms: u32) {
        self.phase = LinkPhase::Idle;
        self.applied_slot = -1;
        self.reconcile(now_ms);
    }

    pub fn on_stack_reset(&mut self, _now_ms: u32) {
        if self.passkey_capture {
            self.passkey_capture = false;
            self.emit(LinkAction {
                typ: LinkActionType::PasskeyCapture,
                enabled: false,
                ..Default::default()
            });
        }
        self.phase = LinkPhase::StackDown;
        self.conn_slot = -1;
        self.adv_slot = -1;
        self.applied_slot = -1;
    }

    pub fn on_advertising_stopped(&mut self, now_ms: u32) {
        if self.phase == LinkPhase::Advertising {
            self.phase = LinkPhase::Idle;
            self.adv_slot = -1;
            self.reconcile(now_ms);
        }
    }

    pub fn on_connected(&mut self, conn_handle: u16, now_ms: u32) {
        self.conn_handle = conn_handle;
        self.conn_slot = if self.phase == LinkPhase::Advertising {
            self.adv_slot
        } else {
            self.applied_slot
        };
        self.conn_pairing_session = self.phase == LinkPhase::Advertising && self.adv_pairing;
        self.conn_encrypted = false;
        self.conn_failed = false;
        self.conn_encryption_failed = false;
        self.conn_params_requested = false;
        self.conn_since_ms = now_ms;
        self.adv_slot = -1;
        self.phase = LinkPhase::Connected;
        self.reconcile(now_ms);
    }

    pub fn on_disconnected(&mut self, conn_handle: u16, now_ms: u32) {
        let ours = matches!(
            self.phase,
            LinkPhase::Connected | LinkPhase::Releasing | LinkPhase::Disconnecting
        );
        if !ours || conn_handle != self.conn_handle {
            return;
        }
        self.finish_disconnect(now_ms);
        self.reconcile(now_ms);
    }

    pub fn on_encryption(&mut self, conn_handle: u16, success: bool, now_ms: u32) {
        if self.phase != LinkPhase::Connected || conn_handle != self.conn_handle {
            return;
        }
        if success {
            self.conn_encrypted = true;
            self.encrypted_since_ms = now_ms;
            if self.passkey_capture {
                self.passkey_capture = false;
                self.emit(LinkAction {
                    typ: LinkActionType::PasskeyCapture,
                    enabled: false,
                    ..Default::default()
                });
            }
        } else if self.conn_pairing_session {
            self.conn_failed = true;
        } else {
            self.conn_encryption_failed = true;
        }
        self.reconcile(now_ms);
    }

    pub fn on_passkey_requested(&mut self, conn_handle: u16, _now_ms: u32) {
        if self.phase != LinkPhase::Connected || conn_handle != self.conn_handle {
            return;
        }
        self.passkey_capture = true;
        self.emit(LinkAction {
            typ: LinkActionType::PasskeyCapture,
            enabled: true,
            ..Default::default()
        });
    }

    pub fn on_pairing_failed(&mut self, conn_handle: u16, now_ms: u32) {
        if self.phase != LinkPhase::Connected || conn_handle != self.conn_handle {
            return;
        }
        // After an SMP failure or timeout the link cannot pair again; drop it
        // and, if the window is still open, advertise for another attempt.
        self.conn_failed = true;
        self.reconcile(now_ms);
    }

    pub fn on_bond_stored(&mut self, slot: i32, now_ms: u32) {
        if !valid_slot(slot) {
            return;
        }
        self.paired[slot as usize] = true;
        if self.pairing_slot == slot {
            self.close_pairing_window();
        }
        if self.phase == LinkPhase::Connected && self.conn_slot == slot {
            // From here on this is an ordinary bonded connection. Keys are
            // stored only after the key exchange on an encrypted link, and the
            // encryption event may still be queued behind this one.
            self.conn_pairing_session = false;
            self.conn_encrypted = true;
        }
        self.reconcile(now_ms);
    }

    fn close_pairing_window(&mut self) {
        if self.pairing_slot >= 0 {
            self.pairing_slot = -1;
            self.emit(LinkAction {
                typ: LinkActionType::PairingWindow,
                slot: -1,
                ..Default::default()
            });
        }
    }

    pub fn request_select(&mut self, slot: i32, settle: bool, now_ms: u32) {
        if !valid_slot(slot) {
            return;
        }
        self.ui_slot = slot;
        if settle {
            self.commit_pending = true;
            self.commit_at_ms = now_ms.wrapping_add(self.timing.settle_ms);
        } else {
            self.commit_selection(now_ms);
        }
        self.reconcile(now_ms);
    }

    pub fn request_next(&mut self, settle: bool, now_ms: u32) {
        self.request_select((self.ui_slot + 1) % SLOT_COUNT as i32, settle, now_ms);
    }

    fn commit_selection(&mut self, _now_ms: u32) {
        self.commit_pending = false;
        if self.ui_slot == self.active_slot {
            return;
        }
        self.active_slot = self.ui_slot;
        if self.pairing_slot >= 0 && self.pairing_slot != self.active_slot {
            // Pairing is bound to the slot it was started on.
            self.close_pairing_window();
        }
        self.emit(LinkAction {
            typ: LinkActionType::MaskInputs,
            slot: self.active_slot,
            ..Default::default()
        });
        self.emit(LinkAction {
            typ: LinkActionType::PersistActiveSlot,
            slot: self.active_slot,
            ..Default::default()
        });
    }

    pub fn request_pair(&mut self, now_ms: u32) {
        if self.commit_pending {
            self.commit_selection(now_ms);
        }
        let slot = self.active_slot;
        if self.slot_occupied(slot) {
            // Re-pairing starts from a clean slot with a fresh address.
            self.pending_clear = slot;
        }
        self.pairing_slot = slot;
        self.pairing_deadline_ms = now_ms.wrapping_add(self.timing.pairing_window_ms);
        self.emit(LinkAction {
            typ: LinkActionType::PairingWindow,
            slot,
            ..Default::default()
        });
        self.reconcile(now_ms);
    }

    pub fn request_cancel_pairing(&mut self, now_ms: u32) {
        self.close_pairing_window();
        self.reconcile(now_ms);
    }

    pub fn request_clear(&mut self, slot: i32, now_ms: u32) {
        if !valid_slot(slot) {
            return;
        }
        if self.pairing_slot == slot {
            self.close_pairing_window();
        }
        self.pending_clear = slot;
        self.reconcile(now_ms);
    }

    pub fn tick(&mut self, now_ms: u32) {
        if self.commit_pending && reached(now_ms, self.commit_at_ms) {
            self.commit_selection(now_ms);
        }
        if self.pairing_slot >= 0 && reached(now_ms, self.pairing_deadline_ms) {
            self.close_pairing_window();
        }
        self.reconcile(now_ms);
    }

    pub fn poll_action(&mut self) -> Option<LinkAction> {
        if self.action_count == 0 {
            return None;
        }
        let action = self.actions[self.action_head];
        self.action_head = (self.action_head + 1) % ACTION_DEPTH;
        self.action_count -= 1;
        Some(action)
    }

    fn emit(&mut self, action: LinkAction) {
        if self.action_count == ACTION_DEPTH {
            // Oldest action is lost; this would be a design bug (actions are
            // drained every loop).
            self.action_head = (self.action_head + 1) % ACTION_DEPTH;
            self.action_count -= 1;
        }
        self.actions[(self.action_head + self.action_count) % ACTION_DEPTH] = action;
        self.action_count += 1;
    }

    fn finish_disconnect(&mut self, now_ms: u32) {
        if self.passkey_capture {
            self.passkey_capture = false;
            self.emit(LinkAction {
                typ: LinkActionType::PasskeyCapture,
                enabled: false,
                ..Default::default()
            });
        }
        self.conn_slot = -1;
        self.conn_pairing_session = false;
        self.conn_encrypted = false;
        self.phase = LinkPhase::Cooldown;
        self.phase_deadline_ms = now_ms.wrapping_add(self.timing.cooldown_ms);
    }

    fn desired_advertising(&self) -> DesiredAdvertising {
        let mut want = DesiredAdvertising::default();
        if self.pending_clear != self.active_slot && self.receiver[self.active_slot as usize] {
            return want; // served by a receiver
        }
        if self.pairing_slot == self.active_slot {
            want = DesiredAdvertising {
                wanted: true,
                slot: self.active_slot,
                pairing: true,
            };
        } else if self.paired[self.active_slot as usize] && self.pending_clear != self.active_slot {
            want = DesiredAdvertising {
                wanted: true,
                slot: self.active_slot,
                pairing: false,
            };
        }
        want
    }

    fn drop_reason(&self, now_ms: u32) -> DropReason {
        if self.pending_clear == self.conn_slot {
            return DropReason::SlotCleared;
        }
        if self.conn_slot != self.active_slot {
            return DropReason::SlotChanged;
        }
        if self.conn_failed {
            return DropReason::PairingFailed;
        }
        if self.conn_encryption_failed {
            return DropReason::EncryptionFailed;
        }
        if self.pairing_slot == self.active_slot && !self.conn_pairing_session {
            return DropReason::PairingRequested;
        }
        if self.conn_pairing_session
            && self.pairing_slot != self.conn_slot
            && !self.paired[self.conn_slot as usize]
        {
            return DropReason::PairingExpired;
        }
        if !self.conn_encrypted
            && !self.conn_pairing_session
            && reached(now_ms, self.conn_since_ms.wrapping_add(self.timing.unencrypted_kick_ms))
        {
            return DropReason::NotEncrypted;
        }
        DropReason::None
    }

    fn begin_drop(&mut self, reason: DropReason, now_ms: u32) {
        self.last_drop = reason;
        self.emit(LinkAction {
            typ: LinkActionType::ReleaseInputs,
            slot: self.conn_slot,
            conn_handle: self.conn_handle,
            ..Default::default()
        });
        self.phase = LinkPhase::Releasing;
        self.phase_deadline_ms = now_ms.wrapping_add(self.timing.release_ms);
    }

    fn reconcile(&mut self, now_ms: u32) {
        // A slot whose identity is not in use can be cleared straight away.
        let identity_busy = self.phase != LinkPhase::Idle && self.phase != LinkPhase::StackDown;
        if self.pending_clear >= 0
            && self.pending_clear != self.applied_slot
            && !(identity_busy && self.pending_clear == self.conn_slot)
        {
            let slot = self.pending_clear;
            self.pending_clear = -1;
            self.paired[slot as usize] = false;
            self.receiver[slot as usize] = false;
            self.emit(LinkAction {
                typ: LinkActionType::ClearSlot,
                slot,
                ..Default::default()
            });
        }

        // Each pass can move one phase forward; a handful of passes settles any
        // state.
        for _pass in 0..8 {
            match self.phase {
                LinkPhase::StackDown => return,

                LinkPhase::Connected => {
                    let reason = self.drop_reason(now_ms);
                    if reason != DropReason::None {
                        self.begin_drop(reason, now_ms);
                        continue;
                    }
                    if self.conn_encrypted
                        && !self.conn_params_requested
                        && reached(
                            now_ms,
                            self.encrypted_since_ms
                                .wrapping_add(self.timing.conn_params_delay_ms),
                        )
                    {
                        self.conn_params_requested = true;
                        self.emit(LinkAction {
                            typ: LinkActionType::RequestConnParams,
                            conn_handle: self.conn_handle,
                            ..Default::default()
                        });
                    }
                    return;
                }

                LinkPhase::Releasing => {
                    if !reached(now_ms, self.phase_deadline_ms) {
                        return;
                    }
                    self.emit(LinkAction {
                        typ: LinkActionType::Terminate,
                        conn_handle: self.conn_handle,
                        reason: self.last_drop,
                        ..Default::default()
                    });
                    self.phase = LinkPhase::Disconnecting;
                    self.phase_deadline_ms =
                        now_ms.wrapping_add(self.timing.disconnect_watchdog_ms);
                    return;
                }

                LinkPhase::Disconnecting => {
                    if !reached(now_ms, self.phase_deadline_ms) {
                        return;
                    }
                    // Watchdog: the stack never reported the disconnect.
                    self.finish_disconnect(now_ms);
                    continue;
                }

                LinkPhase::Cooldown => {
                    if !reached(now_ms, self.phase_deadline_ms) {
                        return;
                    }
                    self.phase = LinkPhase::Idle;
                    continue;
                }

                LinkPhase::Advertising => {
                    let want = self.desired_advertising();
                    let stale = !want.wanted
                        || want.slot != self.adv_slot
                        || want.pairing != self.adv_pairing
                        || self.applied_slot != self.active_slot
                        || self.pending_clear == self.adv_slot;
                    if stale {
                        self.emit(LinkAction {
                            typ: LinkActionType::StopAdvertising,
                            ..Default::default()
                        });
                        self.phase = LinkPhase::Idle;
                        self.adv_slot = -1;
                        continue;
                    }
                    if self.adv_fast
                        && !self.adv_pairing
                        && reached(
                            now_ms,
                            self.adv_started_ms
                                .wrapping_add(self.timing.fast_advertising_ms),
                        )
                    {
                        self.emit(LinkAction {
                            typ: LinkActionType::StopAdvertising,
                            ..Default::default()
                        });
                        self.emit(LinkAction {
                            typ: LinkActionType::StartAdvertising,
                            slot: self.adv_slot,
                            pairing: false,
                            fast: false,
                            ..Default::default()
                        });
                        self.adv_fast = false;
                    }
                    return;
                }

                LinkPhase::Idle => {
                    if self.pending_clear >= 0 {
                        let slot = self.pending_clear;
                        self.pending_clear = -1;
                        self.paired[slot as usize] = false;
                        self.receiver[slot as usize] = false;
                        self.emit(LinkAction {
                            typ: LinkActionType::ClearSlot,
                            slot,
                            ..Default::default()
                        });
                        if slot == self.applied_slot {
                            self.applied_slot = -1; // the address rotated; re-apply it
                        }
                    }
                    if self.applied_slot != self.active_slot {
                        self.emit(LinkAction {
                            typ: LinkActionType::ApplyIdentity,
                            slot: self.active_slot,
                            ..Default::default()
                        });
                        self.applied_slot = self.active_slot;
                    }
                    let want = self.desired_advertising();
                    if !want.wanted {
                        return;
                    }
                    self.emit(LinkAction {
                        typ: LinkActionType::StartAdvertising,
                        slot: want.slot,
                        pairing: want.pairing,
                        fast: true,
                        ..Default::default()
                    });
                    self.phase = LinkPhase::Advertising;
                    self.adv_slot = want.slot;
                    self.adv_pairing = want.pairing;
                    self.adv_fast = true;
                    self.adv_started_ms = now_ms;
                    return;
                }
            }
        }
    }

    /// Milliseconds until `tick()` next has work, capped.
    pub fn next_deadline_ms(&self, now_ms: u32) -> u32 {
        let mut wait = 1000u32;
        let mut consider = |deadline: u32| {
            let delta = now_ms.wrapping_sub(deadline) as i32;
            let until = if delta >= 0 { 0 } else { delta.unsigned_abs() };
            wait = wait.min(until);
        };
        if self.commit_pending {
            consider(self.commit_at_ms);
        }
        if self.pairing_slot >= 0 {
            consider(self.pairing_deadline_ms);
        }
        match self.phase {
            LinkPhase::Releasing | LinkPhase::Disconnecting | LinkPhase::Cooldown => {
                consider(self.phase_deadline_ms);
            }
            LinkPhase::Connected => {
                if !self.conn_encrypted {
                    consider(self.conn_since_ms.wrapping_add(self.timing.unencrypted_kick_ms));
                } else if !self.conn_params_requested {
                    consider(
                        self.encrypted_since_ms
                            .wrapping_add(self.timing.conn_params_delay_ms),
                    );
                }
            }
            LinkPhase::Advertising => {
                if self.adv_fast && !self.adv_pairing {
                    consider(
                        self.adv_started_ms
                            .wrapping_add(self.timing.fast_advertising_ms),
                    );
                }
            }
            _ => {}
        }
        wait
    }

    pub fn snapshot(&self, now_ms: u32) -> LinkSnapshot {
        let mut s = LinkSnapshot {
            phase: self.phase,
            active_slot: self.active_slot,
            ui_slot: self.ui_slot,
            applied_slot: self.applied_slot,
            adv_slot: if self.phase == LinkPhase::Advertising {
                self.adv_slot
            } else {
                -1
            },
            adv_pairing: self.phase == LinkPhase::Advertising && self.adv_pairing,
            adv_fast: self.phase == LinkPhase::Advertising && self.adv_fast,
            ..Default::default()
        };
        let connected = matches!(
            self.phase,
            LinkPhase::Connected | LinkPhase::Releasing | LinkPhase::Disconnecting
        );
        s.conn_slot = if connected { self.conn_slot } else { -1 };
        s.conn_handle = if connected { self.conn_handle } else { 0 };
        s.conn_pairing_session = connected && self.conn_pairing_session;
        s.conn_encrypted = connected && self.conn_encrypted;
        s.pairing_slot = self.pairing_slot;
        if self.pairing_slot >= 0 {
            let remaining = self.pairing_deadline_ms.wrapping_sub(now_ms) as i32;
            s.pairing_remaining_ms = if remaining > 0 { remaining as u32 } else { 0 };
        }
        s.last_drop = self.last_drop;
        s.active_receiver = self.receiver[self.active_slot as usize];
        s
    }
}
