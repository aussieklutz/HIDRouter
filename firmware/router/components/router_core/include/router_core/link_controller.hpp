#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "router_core/hid_types.hpp"

namespace router {

enum class LinkPhase : uint8_t {
    kStackDown,      // BLE host not synced yet
    kIdle,           // no advertising, no connection
    kAdvertising,
    kConnected,
    kReleasing,      // all-released reports sent, waiting for them to drain
    kDisconnecting,  // terminate issued, waiting for the DISCONNECT event
    kCooldown,       // short quiet period before the identity may change
};

const char* link_phase_name(LinkPhase phase);

enum class LinkActionType : uint8_t {
    kApplyIdentity,     // slot: point address, name and bond store at this slot
    kStartAdvertising,  // slot, pairing, fast
    kStopAdvertising,
    kReleaseInputs,     // send empty keyboard/mouse/consumer reports to the current host
    kTerminate,         // conn_handle
    kClearSlot,         // slot: erase bond material and rotate the identity address
    kMaskInputs,        // active slot changed: mask everything held right now
    kPersistActiveSlot, // slot
    kPairingWindow,     // slot (-1 = closed): bond writes allowed only while open
    kPasskeyCapture,    // enabled
    kRequestConnParams, // conn_handle
};

enum class DropReason : uint8_t {
    kNone,
    kSlotChanged,
    kSlotCleared,
    kPairingRequested,
    kPairingExpired,
    kPairingFailed,
    kNotEncrypted,
    kEncryptionFailed,
};

const char* drop_reason_name(DropReason reason);

struct LinkAction {
    LinkActionType type = LinkActionType::kApplyIdentity;
    int slot = -1;
    bool pairing = false;
    bool fast = false;
    bool enabled = false;
    uint16_t conn_handle = 0;
    DropReason reason = DropReason::kNone;
};

struct LinkTiming {
    uint32_t settle_ms = 500;              // button/Scroll Lock cycling
    uint32_t release_ms = 60;              // drain release reports before terminate
    uint32_t disconnect_watchdog_ms = 3000;
    uint32_t cooldown_ms = 250;
    uint32_t pairing_window_ms = 120000;
    uint32_t unencrypted_kick_ms = 10000;
    uint32_t fast_advertising_ms = 30000;
    uint32_t conn_params_delay_ms = 2000;
};

struct LinkSnapshot {
    LinkPhase phase = LinkPhase::kStackDown;
    int active_slot = 0;
    int ui_slot = 0;
    int applied_slot = -1;
    int adv_slot = -1;
    bool adv_pairing = false;
    bool adv_fast = false;
    int conn_slot = -1;
    uint16_t conn_handle = 0;
    bool conn_pairing_session = false;
    bool conn_encrypted = false;
    int pairing_slot = -1;
    uint32_t pairing_remaining_ms = 0;
    DropReason last_drop = DropReason::kNone;
    bool active_receiver = false;  // the active slot is served by a USB receiver, not BLE
};

// The single authority for slot transitions. Pure logic: it consumes BLE and
// user events and emits actions; the router task executes them. Rules:
// - the identity only changes in kIdle (no connection, no advertising);
// - a connection is never dropped without first releasing inputs;
// - the latest requested slot wins; intermediate slots are never advertised.
class LinkController {
public:
    explicit LinkController(LinkTiming timing = LinkTiming{}) : timing_(timing) {}

    void set_timing(const LinkTiming& timing) { timing_ = timing; }
    const LinkTiming& timing() const { return timing_; }

    // Initial state from persistence, before the stack is up.
    void restore(int active_slot, const std::array<bool, kSlotCount>& paired,
                 const std::array<bool, kSlotCount>& receivers = {});
    void set_slot_paired(int slot, bool paired);
    bool slot_paired(int slot) const;
    // A slot with a bound receiver never advertises; its traffic goes over
    // ESP-NOW. Clearing or re-pairing the slot unbinds the receiver.
    void set_slot_receiver(int slot, bool bound);
    bool slot_receiver(int slot) const;
    bool slot_occupied(int slot) const { return slot_paired(slot) || slot_receiver(slot); }
    // The slot store exchanged two records: renumber everything that refers to
    // them. Identities move with their records, so a live connection or an
    // advertisement simply continues under the other slot number.
    void swap_slots(int a, int b);

    // BLE events.
    void on_stack_ready(uint32_t now_ms);
    void on_stack_reset(uint32_t now_ms);
    void on_advertising_stopped(uint32_t now_ms);
    void on_connected(uint16_t conn_handle, uint32_t now_ms);
    void on_disconnected(uint16_t conn_handle, uint32_t now_ms);
    void on_encryption(uint16_t conn_handle, bool success, uint32_t now_ms);
    void on_passkey_requested(uint16_t conn_handle, uint32_t now_ms);
    void on_pairing_failed(uint16_t conn_handle, uint32_t now_ms);
    void on_bond_stored(int slot, uint32_t now_ms);

    // User/tool requests.
    void request_select(int slot, bool settle, uint32_t now_ms);
    void request_next(bool settle, uint32_t now_ms);
    void request_pair(uint32_t now_ms);
    void request_cancel_pairing(uint32_t now_ms);
    void request_clear(int slot, uint32_t now_ms);

    void tick(uint32_t now_ms);

    bool poll_action(LinkAction* action);
    LinkSnapshot snapshot(uint32_t now_ms) const;

    // Milliseconds until tick() next has work, capped.
    uint32_t next_deadline_ms(uint32_t now_ms) const;

private:
    struct DesiredAdvertising {
        bool wanted = false;
        int slot = -1;
        bool pairing = false;
    };

    void emit(const LinkAction& action);
    void reconcile(uint32_t now_ms);
    void commit_selection(uint32_t now_ms);
    void close_pairing_window();
    DropReason drop_reason(uint32_t now_ms) const;
    DesiredAdvertising desired_advertising() const;
    void begin_drop(DropReason reason, uint32_t now_ms);
    void finish_disconnect(uint32_t now_ms);

    LinkTiming timing_;
    LinkPhase phase_ = LinkPhase::kStackDown;
    std::array<bool, kSlotCount> paired_ = {};
    std::array<bool, kSlotCount> receiver_ = {};

    int active_slot_ = 0;
    int ui_slot_ = 0;
    bool commit_pending_ = false;
    uint32_t commit_at_ms_ = 0;
    int applied_slot_ = -1;

    int adv_slot_ = -1;
    bool adv_pairing_ = false;
    bool adv_fast_ = false;
    uint32_t adv_started_ms_ = 0;

    uint16_t conn_handle_ = 0;
    int conn_slot_ = -1;
    bool conn_pairing_session_ = false;
    bool conn_encrypted_ = false;
    bool conn_failed_ = false;
    bool conn_encryption_failed_ = false;
    bool conn_params_requested_ = false;
    bool passkey_capture_ = false;
    uint32_t conn_since_ms_ = 0;
    uint32_t encrypted_since_ms_ = 0;

    int pairing_slot_ = -1;
    uint32_t pairing_deadline_ms_ = 0;
    int pending_clear_ = -1;

    uint32_t phase_deadline_ms_ = 0;
    DropReason last_drop_ = DropReason::kNone;

    static constexpr size_t kActionDepth = 32;
    std::array<LinkAction, kActionDepth> actions_ = {};
    size_t action_head_ = 0;
    size_t action_count_ = 0;
};

}  // namespace router
