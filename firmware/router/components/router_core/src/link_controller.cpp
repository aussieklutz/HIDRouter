#include "router_core/link_controller.hpp"

#include <algorithm>
#include <utility>

namespace router {

namespace {

bool reached(uint32_t now_ms, uint32_t deadline_ms) {
    return static_cast<int32_t>(now_ms - deadline_ms) >= 0;
}

bool valid_slot(int slot) {
    return slot >= 0 && slot < kSlotCount;
}

}  // namespace

const char* link_phase_name(LinkPhase phase) {
    switch (phase) {
        case LinkPhase::kStackDown:
            return "stack_down";
        case LinkPhase::kIdle:
            return "idle";
        case LinkPhase::kAdvertising:
            return "advertising";
        case LinkPhase::kConnected:
            return "connected";
        case LinkPhase::kReleasing:
            return "releasing";
        case LinkPhase::kDisconnecting:
            return "disconnecting";
        case LinkPhase::kCooldown:
            return "cooldown";
    }
    return "unknown";
}

const char* drop_reason_name(DropReason reason) {
    switch (reason) {
        case DropReason::kNone:
            return "none";
        case DropReason::kSlotChanged:
            return "slot_changed";
        case DropReason::kSlotCleared:
            return "slot_cleared";
        case DropReason::kPairingRequested:
            return "pairing_requested";
        case DropReason::kPairingExpired:
            return "pairing_expired";
        case DropReason::kPairingFailed:
            return "pairing_failed";
        case DropReason::kNotEncrypted:
            return "not_encrypted";
        case DropReason::kEncryptionFailed:
            return "encryption_failed";
    }
    return "unknown";
}

void LinkController::emit(const LinkAction& action) {
    if (action_count_ == kActionDepth) {
        // Oldest action is lost; this would be a design bug (actions are drained every loop).
        action_head_ = (action_head_ + 1) % kActionDepth;
        --action_count_;
    }
    actions_[(action_head_ + action_count_) % kActionDepth] = action;
    ++action_count_;
}

bool LinkController::poll_action(LinkAction* action) {
    if (action_count_ == 0) {
        return false;
    }
    *action = actions_[action_head_];
    action_head_ = (action_head_ + 1) % kActionDepth;
    --action_count_;
    return true;
}

void LinkController::restore(int active_slot, const std::array<bool, kSlotCount>& paired,
                             const std::array<bool, kSlotCount>& receivers) {
    active_slot_ = valid_slot(active_slot) ? active_slot : 0;
    ui_slot_ = active_slot_;
    paired_ = paired;
    receiver_ = receivers;
}

void LinkController::set_slot_paired(int slot, bool paired) {
    if (valid_slot(slot)) {
        paired_[static_cast<size_t>(slot)] = paired;
    }
}

bool LinkController::slot_paired(int slot) const {
    return valid_slot(slot) && paired_[static_cast<size_t>(slot)];
}

void LinkController::set_slot_receiver(int slot, bool bound) {
    if (valid_slot(slot)) {
        receiver_[static_cast<size_t>(slot)] = bound;
    }
}

bool LinkController::slot_receiver(int slot) const {
    return valid_slot(slot) && receiver_[static_cast<size_t>(slot)];
}

void LinkController::on_stack_ready(uint32_t now_ms) {
    phase_ = LinkPhase::kIdle;
    applied_slot_ = -1;
    reconcile(now_ms);
}

void LinkController::on_stack_reset(uint32_t now_ms) {
    (void)now_ms;
    if (passkey_capture_) {
        passkey_capture_ = false;
        emit(LinkAction{.type = LinkActionType::kPasskeyCapture, .enabled = false});
    }
    phase_ = LinkPhase::kStackDown;
    conn_slot_ = -1;
    adv_slot_ = -1;
    applied_slot_ = -1;
}

void LinkController::on_advertising_stopped(uint32_t now_ms) {
    if (phase_ == LinkPhase::kAdvertising) {
        phase_ = LinkPhase::kIdle;
        adv_slot_ = -1;
        reconcile(now_ms);
    }
}

void LinkController::on_connected(uint16_t conn_handle, uint32_t now_ms) {
    conn_handle_ = conn_handle;
    conn_slot_ = phase_ == LinkPhase::kAdvertising ? adv_slot_ : applied_slot_;
    conn_pairing_session_ = phase_ == LinkPhase::kAdvertising && adv_pairing_;
    conn_encrypted_ = false;
    conn_failed_ = false;
    conn_encryption_failed_ = false;
    conn_params_requested_ = false;
    conn_since_ms_ = now_ms;
    adv_slot_ = -1;
    phase_ = LinkPhase::kConnected;
    reconcile(now_ms);
}

void LinkController::on_disconnected(uint16_t conn_handle, uint32_t now_ms) {
    const bool ours = phase_ == LinkPhase::kConnected || phase_ == LinkPhase::kReleasing ||
                      phase_ == LinkPhase::kDisconnecting;
    if (!ours || conn_handle != conn_handle_) {
        return;
    }
    finish_disconnect(now_ms);
    reconcile(now_ms);
}

void LinkController::finish_disconnect(uint32_t now_ms) {
    if (passkey_capture_) {
        passkey_capture_ = false;
        emit(LinkAction{.type = LinkActionType::kPasskeyCapture, .enabled = false});
    }
    conn_slot_ = -1;
    conn_pairing_session_ = false;
    conn_encrypted_ = false;
    phase_ = LinkPhase::kCooldown;
    phase_deadline_ms_ = now_ms + timing_.cooldown_ms;
}

void LinkController::on_encryption(uint16_t conn_handle, bool success, uint32_t now_ms) {
    if (phase_ != LinkPhase::kConnected || conn_handle != conn_handle_) {
        return;
    }
    if (success) {
        conn_encrypted_ = true;
        encrypted_since_ms_ = now_ms;
        if (passkey_capture_) {
            passkey_capture_ = false;
            emit(LinkAction{.type = LinkActionType::kPasskeyCapture, .enabled = false});
        }
    } else if (conn_pairing_session_) {
        conn_failed_ = true;
    } else {
        conn_encryption_failed_ = true;
    }
    reconcile(now_ms);
}

void LinkController::on_passkey_requested(uint16_t conn_handle, uint32_t now_ms) {
    (void)now_ms;
    if (phase_ != LinkPhase::kConnected || conn_handle != conn_handle_) {
        return;
    }
    passkey_capture_ = true;
    emit(LinkAction{.type = LinkActionType::kPasskeyCapture, .enabled = true});
}

void LinkController::swap_slots(int a, int b) {
    if (!valid_slot(a) || !valid_slot(b) || a == b) {
        return;
    }
    std::swap(paired_[static_cast<size_t>(a)], paired_[static_cast<size_t>(b)]);
    std::swap(receiver_[static_cast<size_t>(a)], receiver_[static_cast<size_t>(b)]);
    auto remap = [a, b](int& s) {
        if (s == a) {
            s = b;
        } else if (s == b) {
            s = a;
        }
    };
    remap(active_slot_);
    remap(ui_slot_);
    remap(applied_slot_);
    remap(adv_slot_);
    remap(conn_slot_);
    remap(pairing_slot_);
    remap(pending_clear_);
}

void LinkController::on_pairing_failed(uint16_t conn_handle, uint32_t now_ms) {
    if (phase_ != LinkPhase::kConnected || conn_handle != conn_handle_) {
        return;
    }
    // After an SMP failure or timeout the link cannot pair again; drop it and,
    // if the window is still open, advertise for another attempt.
    conn_failed_ = true;
    reconcile(now_ms);
}

void LinkController::on_bond_stored(int slot, uint32_t now_ms) {
    if (!valid_slot(slot)) {
        return;
    }
    paired_[static_cast<size_t>(slot)] = true;
    if (pairing_slot_ == slot) {
        close_pairing_window();
    }
    if (phase_ == LinkPhase::kConnected && conn_slot_ == slot) {
        // From here on this is an ordinary bonded connection. Keys are stored
        // only after the key exchange on an encrypted link, and the encryption
        // event may still be queued behind this one: do not drop the link
        // for being unencrypted in between.
        conn_pairing_session_ = false;
        conn_encrypted_ = true;
    }
    reconcile(now_ms);
}

void LinkController::close_pairing_window() {
    if (pairing_slot_ >= 0) {
        pairing_slot_ = -1;
        emit(LinkAction{.type = LinkActionType::kPairingWindow, .slot = -1});
    }
}

void LinkController::request_select(int slot, bool settle, uint32_t now_ms) {
    if (!valid_slot(slot)) {
        return;
    }
    ui_slot_ = slot;
    if (settle) {
        commit_pending_ = true;
        commit_at_ms_ = now_ms + timing_.settle_ms;
    } else {
        commit_selection(now_ms);
    }
    reconcile(now_ms);
}

void LinkController::request_next(bool settle, uint32_t now_ms) {
    request_select((ui_slot_ + 1) % kSlotCount, settle, now_ms);
}

void LinkController::commit_selection(uint32_t now_ms) {
    (void)now_ms;
    commit_pending_ = false;
    if (ui_slot_ == active_slot_) {
        return;
    }
    active_slot_ = ui_slot_;
    if (pairing_slot_ >= 0 && pairing_slot_ != active_slot_) {
        // Pairing is bound to the slot it was started on.
        close_pairing_window();
    }
    emit(LinkAction{.type = LinkActionType::kMaskInputs, .slot = active_slot_});
    emit(LinkAction{.type = LinkActionType::kPersistActiveSlot, .slot = active_slot_});
}

void LinkController::request_pair(uint32_t now_ms) {
    if (commit_pending_) {
        commit_selection(now_ms);
    }
    const int slot = active_slot_;
    if (slot_occupied(slot)) {
        // Re-pairing starts from a clean slot with a fresh address (and no receiver).
        pending_clear_ = slot;
    }
    pairing_slot_ = slot;
    pairing_deadline_ms_ = now_ms + timing_.pairing_window_ms;
    emit(LinkAction{.type = LinkActionType::kPairingWindow, .slot = slot});
    reconcile(now_ms);
}

void LinkController::request_cancel_pairing(uint32_t now_ms) {
    close_pairing_window();
    reconcile(now_ms);
}

void LinkController::request_clear(int slot, uint32_t now_ms) {
    if (!valid_slot(slot)) {
        return;
    }
    if (pairing_slot_ == slot) {
        close_pairing_window();
    }
    pending_clear_ = slot;
    reconcile(now_ms);
}

void LinkController::tick(uint32_t now_ms) {
    if (commit_pending_ && reached(now_ms, commit_at_ms_)) {
        commit_selection(now_ms);
    }
    if (pairing_slot_ >= 0 && reached(now_ms, pairing_deadline_ms_)) {
        close_pairing_window();
    }
    reconcile(now_ms);
}

LinkController::DesiredAdvertising LinkController::desired_advertising() const {
    DesiredAdvertising want;
    if (pending_clear_ != active_slot_ && receiver_[static_cast<size_t>(active_slot_)]) {
        return want;  // served by a receiver
    }
    if (pairing_slot_ == active_slot_) {
        want = {true, active_slot_, true};
    } else if (paired_[static_cast<size_t>(active_slot_)] && pending_clear_ != active_slot_) {
        want = {true, active_slot_, false};
    }
    return want;
}

DropReason LinkController::drop_reason(uint32_t now_ms) const {
    if (pending_clear_ == conn_slot_) {
        return DropReason::kSlotCleared;
    }
    if (conn_slot_ != active_slot_) {
        return DropReason::kSlotChanged;
    }
    if (conn_failed_) {
        return DropReason::kPairingFailed;
    }
    if (conn_encryption_failed_) {
        return DropReason::kEncryptionFailed;
    }
    if (pairing_slot_ == active_slot_ && !conn_pairing_session_) {
        return DropReason::kPairingRequested;
    }
    if (conn_pairing_session_ && pairing_slot_ != conn_slot_ && !paired_[static_cast<size_t>(conn_slot_)]) {
        return DropReason::kPairingExpired;
    }
    if (!conn_encrypted_ && !conn_pairing_session_ &&
        reached(now_ms, conn_since_ms_ + timing_.unencrypted_kick_ms)) {
        return DropReason::kNotEncrypted;
    }
    return DropReason::kNone;
}

void LinkController::begin_drop(DropReason reason, uint32_t now_ms) {
    last_drop_ = reason;
    emit(LinkAction{.type = LinkActionType::kReleaseInputs, .slot = conn_slot_, .conn_handle = conn_handle_});
    phase_ = LinkPhase::kReleasing;
    phase_deadline_ms_ = now_ms + timing_.release_ms;
}

void LinkController::reconcile(uint32_t now_ms) {
    // A slot whose identity is not in use can be cleared straight away.
    const bool identity_busy = phase_ != LinkPhase::kIdle && phase_ != LinkPhase::kStackDown;
    if (pending_clear_ >= 0 && pending_clear_ != applied_slot_ && !(identity_busy && pending_clear_ == conn_slot_)) {
        const int slot = pending_clear_;
        pending_clear_ = -1;
        paired_[static_cast<size_t>(slot)] = false;
        receiver_[static_cast<size_t>(slot)] = false;
        emit(LinkAction{.type = LinkActionType::kClearSlot, .slot = slot});
    }

    // Each pass can move one phase forward; a handful of passes settles any state.
    for (int pass = 0; pass < 8; ++pass) {
        switch (phase_) {
            case LinkPhase::kStackDown:
                return;

            case LinkPhase::kConnected: {
                const DropReason reason = drop_reason(now_ms);
                if (reason != DropReason::kNone) {
                    begin_drop(reason, now_ms);
                    continue;
                }
                if (conn_encrypted_ && !conn_params_requested_ &&
                    reached(now_ms, encrypted_since_ms_ + timing_.conn_params_delay_ms)) {
                    conn_params_requested_ = true;
                    emit(LinkAction{.type = LinkActionType::kRequestConnParams, .conn_handle = conn_handle_});
                }
                return;
            }

            case LinkPhase::kReleasing:
                if (!reached(now_ms, phase_deadline_ms_)) {
                    return;
                }
                emit(LinkAction{.type = LinkActionType::kTerminate, .conn_handle = conn_handle_, .reason = last_drop_});
                phase_ = LinkPhase::kDisconnecting;
                phase_deadline_ms_ = now_ms + timing_.disconnect_watchdog_ms;
                return;

            case LinkPhase::kDisconnecting:
                if (!reached(now_ms, phase_deadline_ms_)) {
                    return;
                }
                // Watchdog: the stack never reported the disconnect. Treat the
                // link as gone rather than wedging every future transition.
                finish_disconnect(now_ms);
                continue;

            case LinkPhase::kCooldown:
                if (!reached(now_ms, phase_deadline_ms_)) {
                    return;
                }
                phase_ = LinkPhase::kIdle;
                continue;

            case LinkPhase::kAdvertising: {
                const DesiredAdvertising want = desired_advertising();
                const bool stale = !want.wanted || want.slot != adv_slot_ || want.pairing != adv_pairing_ ||
                                   applied_slot_ != active_slot_ || pending_clear_ == adv_slot_;
                if (stale) {
                    emit(LinkAction{.type = LinkActionType::kStopAdvertising});
                    phase_ = LinkPhase::kIdle;
                    adv_slot_ = -1;
                    continue;
                }
                if (adv_fast_ && !adv_pairing_ && reached(now_ms, adv_started_ms_ + timing_.fast_advertising_ms)) {
                    emit(LinkAction{.type = LinkActionType::kStopAdvertising});
                    emit(LinkAction{.type = LinkActionType::kStartAdvertising,
                                    .slot = adv_slot_,
                                    .pairing = false,
                                    .fast = false});
                    adv_fast_ = false;
                }
                return;
            }

            case LinkPhase::kIdle: {
                if (pending_clear_ >= 0) {
                    const int slot = pending_clear_;
                    pending_clear_ = -1;
                    paired_[static_cast<size_t>(slot)] = false;
                    receiver_[static_cast<size_t>(slot)] = false;
                    emit(LinkAction{.type = LinkActionType::kClearSlot, .slot = slot});
                    if (slot == applied_slot_) {
                        applied_slot_ = -1;  // the address rotated; re-apply it
                    }
                }
                if (applied_slot_ != active_slot_) {
                    emit(LinkAction{.type = LinkActionType::kApplyIdentity, .slot = active_slot_});
                    applied_slot_ = active_slot_;
                }
                const DesiredAdvertising want = desired_advertising();
                if (!want.wanted) {
                    return;
                }
                emit(LinkAction{.type = LinkActionType::kStartAdvertising,
                                .slot = want.slot,
                                .pairing = want.pairing,
                                .fast = true});
                phase_ = LinkPhase::kAdvertising;
                adv_slot_ = want.slot;
                adv_pairing_ = want.pairing;
                adv_fast_ = true;
                adv_started_ms_ = now_ms;
                return;
            }
        }
    }
}

uint32_t LinkController::next_deadline_ms(uint32_t now_ms) const {
    uint32_t wait = 1000;
    auto consider = [&](uint32_t deadline) {
        const int32_t delta = static_cast<int32_t>(deadline - now_ms);
        wait = std::min<uint32_t>(wait, delta <= 0 ? 0u : static_cast<uint32_t>(delta));
    };
    if (commit_pending_) {
        consider(commit_at_ms_);
    }
    if (pairing_slot_ >= 0) {
        consider(pairing_deadline_ms_);
    }
    switch (phase_) {
        case LinkPhase::kReleasing:
        case LinkPhase::kDisconnecting:
        case LinkPhase::kCooldown:
            consider(phase_deadline_ms_);
            break;
        case LinkPhase::kConnected:
            if (!conn_encrypted_) {
                consider(conn_since_ms_ + timing_.unencrypted_kick_ms);
            } else if (!conn_params_requested_) {
                consider(encrypted_since_ms_ + timing_.conn_params_delay_ms);
            }
            break;
        case LinkPhase::kAdvertising:
            if (adv_fast_ && !adv_pairing_) {
                consider(adv_started_ms_ + timing_.fast_advertising_ms);
            }
            break;
        default:
            break;
    }
    return wait;
}

LinkSnapshot LinkController::snapshot(uint32_t now_ms) const {
    LinkSnapshot s;
    s.phase = phase_;
    s.active_slot = active_slot_;
    s.ui_slot = ui_slot_;
    s.applied_slot = applied_slot_;
    s.adv_slot = phase_ == LinkPhase::kAdvertising ? adv_slot_ : -1;
    s.adv_pairing = phase_ == LinkPhase::kAdvertising && adv_pairing_;
    s.adv_fast = phase_ == LinkPhase::kAdvertising && adv_fast_;
    const bool connected = phase_ == LinkPhase::kConnected || phase_ == LinkPhase::kReleasing ||
                           phase_ == LinkPhase::kDisconnecting;
    s.conn_slot = connected ? conn_slot_ : -1;
    s.conn_handle = connected ? conn_handle_ : 0;
    s.conn_pairing_session = connected && conn_pairing_session_;
    s.conn_encrypted = connected && conn_encrypted_;
    s.pairing_slot = pairing_slot_;
    if (pairing_slot_ >= 0) {
        const int32_t remaining = static_cast<int32_t>(pairing_deadline_ms_ - now_ms);
        s.pairing_remaining_ms = remaining > 0 ? static_cast<uint32_t>(remaining) : 0;
    }
    s.last_drop = last_drop_;
    s.active_receiver = receiver_[static_cast<size_t>(active_slot_)];
    return s;
}

}  // namespace router
