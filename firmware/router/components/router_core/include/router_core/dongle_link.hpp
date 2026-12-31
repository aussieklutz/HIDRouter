#pragma once

#include <cstddef>
#include <cstdint>

#include "router_core/dongle_protocol.hpp"
#include "router_core/hid_types.hpp"

// Policy for both ends of the router <-> receiver link. Pure logic: the
// firmware moves frames and USB reports; these classes decide what to send.
namespace router::dongle {

// Everything that can be held: keyboard, mouse buttons, consumer usage.
struct HeldState {
    KeyboardState keyboard;
    uint8_t buttons = 0;
    uint16_t consumer = 0;

    bool empty() const { return keyboard.empty() && buttons == 0 && consumer == 0; }
    bool operator==(const HeldState& other) const {
        return keyboard == other.keyboard && buttons == other.buttons && consumer == other.consumer;
    }
    bool operator!=(const HeldState& other) const { return !(*this == other); }
};

// Held-state transitions not yet delivered, oldest first. A tap is a press and
// a release; keeping only the latest state would lose taps that start and end
// while a frame (or a USB report) is outstanding. When full, the newest entry
// is overwritten, which merges the two most recent transitions.
template <size_t N>
class HeldQueue {
public:
    void push(const HeldState& state) {
        if (count_ == N) {
            items_[(head_ + N - 1) % N] = state;
            return;
        }
        items_[(head_ + count_) % N] = state;
        ++count_;
    }
    const HeldState& front() const { return items_[head_]; }
    void pop() {
        if (count_ > 0) {
            head_ = (head_ + 1) % N;
            --count_;
        }
    }
    void clear() { head_ = count_ = 0; }
    bool empty() const { return count_ == 0; }
    size_t size() const { return count_; }

private:
    HeldState items_[N];
    size_t head_ = 0;
    size_t count_ = 0;
};

struct SenderTiming {
    uint32_t held_refresh_ms = 20;     // resend state while anything is held
    uint32_t idle_refresh_ms = 1000;   // heartbeat when nothing is held
    uint32_t ack_timeout_ms = 250;     // no send callback: treat the frame as lost. The radio can be
                                       // busy for 50 ms; giving up sooner would send motion twice
    uint32_t retry_ms = 4;             // first retry after a lost frame, doubling
    uint32_t max_retry_ms = 250;
    uint32_t doze_retry_ms = 9;        // retry spacing while the receiver dozes (< its 10 ms wake window)
    uint32_t doze_refresh_ms = 4000;   // heartbeat to a dozing, unselected receiver (it allows 10 s)
    uint32_t offline_after_ms = 3000;  // nothing authenticated from the receiver
    uint32_t offline_probe_ms = 5000;  // retry spacing to an offline, unselected receiver
    uint8_t drop_motion_after = 8;     // consecutive losses before stale motion is dropped
};

struct SenderStats {
    uint32_t frames = 0;
    uint32_t acked = 0;
    uint32_t lost = 0;           // radio reported no ACK, or no callback in time
    uint32_t ack_timeouts = 0;
    uint32_t motion_dropped = 0;
    uint32_t statuses = 0;
};

// Router side, one per bound receiver.
//
// - At most one frame is in flight. Motion that arrives meanwhile is folded into
//   the next frame. Held-state changes are queued and sent in order, each until
//   acknowledged, so a quick tap survives a busy or lossy link.
// - Keyboard, buttons and consumer are sent as absolute state, refreshed every
//   20 ms while anything is held (the receiver releases on its own if refreshes
//   stop) and every second otherwise (a heartbeat that keeps presence known).
// - Motion is a delta. When the radio reports a frame lost, its motion goes
//   back into the accumulator and is resent; after repeated losses it is
//   dropped rather than delivered as one late lurch.
// - A receiver that is not selected is sent "selected = false" with everything
//   released, so a receiver can never keep a key held for a slot that is not
//   active.
// - A dozing receiver (its status says so) hears only during short wake
//   windows: lost frames are retried at a fixed short spacing instead of
//   backing off, and do not count towards dropping motion.
// - A receiver that has gone quiet is offline, whatever its last status said:
//   retries back off, to one every few seconds when it is not selected. It
//   sends a status every second once it is back, and that ends the back-off.
class DongleSender {
public:
    explicit DongleSender(SenderTiming timing = SenderTiming{}) : timing_(timing) {}

    void reset();
    void set_selected(bool selected);
    bool selected() const { return selected_; }

    void set_keyboard(const KeyboardState& keyboard);
    void set_buttons(uint8_t buttons);
    void set_consumer(uint16_t consumer);
    void add_motion(const MouseSample& sample);
    void release_all();
    // The receiver's epoch, learned from its authenticated frames; echoed in
    // every state frame (the receiver ignores content without it).
    void set_peer_epoch(uint32_t epoch);
    uint32_t peer_epoch() const { return peer_epoch_; }
    // Slot number (1-6) and colour shown by the receiver; a change goes out
    // in the next frame, so swaps and colour changes reach it at once.
    void set_identity(uint8_t slot, uint8_t color);
    // Transmit power for the receiver (dBm); a change goes out in the next frame.
    void set_tx_dbm(uint8_t dbm);

    // The next frame to send, if one is due. The caller must report the radio's
    // result with on_send_result().
    bool poll(uint32_t now_ms, StateMessage* out);
    void on_send_result(bool delivered, uint32_t now_ms);
    void on_status(const StatusMessage& status, uint32_t now_ms);
    // Any authenticated frame arrived, even one whose status is not usable yet.
    void note_heard(uint32_t now_ms);
    // Another slot is in active use. A frame nobody answers can keep the radio
    // busy for 60 ms, so meanwhile a receiver that is offline is not called at
    // all, nor a dozing one with a mere heartbeat. Both announce themselves.
    // Other content for a receiver we hear does not wait.
    void set_background(bool background) { background_ = background; }

    bool online(uint32_t now_ms) const;
    bool has_status() const { return has_status_; }
    const StatusMessage& status() const { return status_; }
    uint32_t last_status_ms() const { return last_status_ms_; }
    bool in_flight() const { return in_flight_; }
    bool peer_dozing() const { return has_status_ && status_.dozing; }
    // Something beyond a heartbeat is waiting: input, a release, a selection
    // or identity change. A dozing peer's heartbeats can wait; this cannot.
    bool urgent() const { return important_ || !queue_.empty() || motion_pending(); }
    bool held() const { return !held_.empty(); }
    size_t queued() const { return queue_.size(); }
    const SenderStats& stats() const { return stats_; }
    uint32_t next_deadline_ms(uint32_t now_ms) const;

private:
    bool motion_pending() const { return dx_ != 0 || dy_ != 0 || wheel_ != 0 || pan_ != 0; }
    bool heard(uint32_t now_ms) const;
    bool held_back(uint32_t now_ms) const;
    void lost(uint32_t now_ms);
    void drop_motion();

    SenderTiming timing_;
    bool selected_ = false;
    uint32_t peer_epoch_ = 0;
    uint8_t slot_ = 0;
    uint8_t color_ = 0xFF;
    uint8_t tx_dbm_ = 0;
    HeldState held_;                 // latest
    HeldQueue<128> queue_;           // changes not yet acknowledged; front goes next
    bool in_flight_queued_ = false;  // the frame in flight carries queue_.front()
    int32_t dx_ = 0;
    int32_t dy_ = 0;
    int32_t wheel_ = 0;
    int32_t pan_ = 0;

    bool dirty_ = true;
    bool important_ = true;           // content beyond a heartbeat is pending
    bool in_flight_important_ = false;
    bool in_flight_ = false;
    StateMessage in_flight_msg_;
    uint32_t in_flight_since_ms_ = 0;
    uint32_t last_frame_ms_ = 0;
    bool sent_any_ = false;
    uint32_t retry_at_ms_ = 0;
    bool retry_wait_ = false;
    uint8_t consecutive_losses_ = 0;

    bool has_status_ = false;
    StatusMessage status_;
    uint32_t last_status_ms_ = 0;
    bool heard_any_ = false;
    uint32_t last_heard_ms_ = 0;
    bool background_ = false;
    SenderStats stats_;
};

struct ReceiverTiming {
    uint32_t hold_timeout_ms = 150;     // release everything if refreshes stop
    uint32_t status_interval_ms = 1000;
    uint32_t status_min_gap_ms = 10;
    uint32_t router_lost_ms = 3000;
    uint32_t router_lost_dozing_ms = 10000;  // the router may hold back a dozing receiver's heartbeats
    uint32_t doze_after_ms = 2000;      // not needed for this long: let the radio sleep
    uint32_t idle_doze_ms = 300000;     // selected, but no input for this long: doze too
};

struct MouseOut {
    uint8_t buttons = 0;
    int16_t x = 0;
    int16_t y = 0;
    int8_t wheel = 0;
    int8_t pan = 0;
};

// Receiver side. Turns state frames into USB reports and owns the failsafe:
// with the computer on a wired USB port, the receiver is the only place that
// can guarantee a held key is released when the router goes quiet.
class ReceiverCore {
public:
    explicit ReceiverCore(ReceiverTiming timing = ReceiverTiming{}) : timing_(timing) {}

    void reset();
    // This receiver's epoch (persisted boot counter). State frames must echo it.
    void set_epoch(uint32_t epoch) { epoch_ = epoch; }
    // From every authenticated router frame; echoed in status messages.
    void note_router_epoch(uint32_t epoch);
    // False when the frame does not echo our epoch (stale or replayed): ignored.
    bool on_state(const StateMessage& state, uint32_t now_ms);
    void tick(uint32_t now_ms);

    bool selected() const { return selected_; }
    // From the latest accepted frame: the slot number (1-6, 0 unknown) and
    // colour the router assigns this receiver.
    uint8_t slot() const { return slot_; }
    uint8_t color() const { return color_; }
    // Transmit power the router asks for (dBm), 0 until it has said.
    uint8_t tx_dbm() const { return tx_dbm_; }
    // Reported to the router in every status: temperature and power in use.
    void set_radio_info(int8_t temp_c, uint8_t tx_dbm);
    bool router_online(uint32_t now_ms) const;
    uint16_t hold_releases() const { return hold_releases_; }
    uint32_t next_deadline_ms(uint32_t now_ms) const;

    // USB output: pending_*() say what should be sent next; *_sent() commits it
    // once the USB stack has accepted the report.
    bool pending_keyboard(KeyboardState* out) const;
    void keyboard_sent(const KeyboardState& sent);
    bool pending_mouse(int32_t limit, MouseOut* out) const;
    void mouse_sent(const MouseOut& sent);
    bool pending_consumer(uint16_t* out) const;
    void consumer_sent(uint16_t sent);

    // True once per new key or button press. Lets a suspended computer be woken
    // by a deliberate press, not by the mouse being nudged.
    bool take_wake_request();

    void set_usb(uint8_t leds, bool mounted, bool suspended, bool remote_wakeup);
    bool poll_status(uint32_t now_ms, StatusMessage* out);

    // Power: the receiver is engaged while it is selected by a router it
    // hears, plugged into an awake computer, and has had input (or been
    // selected) within idle_doze_ms; and while it still has something to
    // deliver. Once it has not been engaged for doze_after_ms its radio may
    // sleep between short wake windows; selection or the next input wakes it
    // within one interval.
    bool wants_doze(uint32_t now_ms) const;
    void set_dozing(bool dozing);
    bool dozing() const { return status_.dozing; }

private:
    bool held() const { return !held_.empty(); }
    // What USB should carry next: the oldest undelivered transition, else the latest.
    const HeldState& target() const { return out_.empty() ? held_ : out_.front(); }
    void advance();
    void release();
    bool engaged(uint32_t now_ms) const;

    ReceiverTiming timing_;
    uint32_t epoch_ = 0;
    uint32_t router_epoch_ = 0;
    bool selected_ = false;
    uint8_t slot_ = 0;
    uint8_t color_ = 0xFF;
    uint8_t tx_dbm_ = 0;
    bool heard_ = false;
    uint32_t last_state_ms_ = 0;

    HeldState held_;     // latest from the router
    HeldQueue<16> out_;  // transitions not yet fully handed to USB
    int32_t dx_ = 0;
    int32_t dy_ = 0;
    int32_t wheel_ = 0;
    int32_t pan_ = 0;

    HeldState sent_;     // what the computer last received
    bool wake_request_ = false;
    uint16_t hold_releases_ = 0;

    StatusMessage status_;
    bool status_dirty_ = true;
    bool status_sent_any_ = false;
    uint32_t last_status_ms_ = 0;
    uint32_t engaged_ms_ = 0;   // last tick() at which the receiver was engaged
    uint32_t activity_ms_ = 0;  // last input (or selection) from the router
};

}  // namespace router::dongle
