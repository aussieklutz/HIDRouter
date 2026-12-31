#pragma once

#include <cstdint>

#include "dongle_radio.hpp"
#include "esp_err.h"
#include "json_writer.hpp"
#include "router.hpp"
#include "router_core/dongle_link.hpp"
#include "router_core/input_pipeline.hpp"
#include "router_core/rate_control.hpp"
#include "router_core/stall_recorder.hpp"
#include "slot_store.hpp"

// Slots served by USB receivers over ESP-NOW. Owned by the router task; not
// thread-safe. The radio callbacks only post RouterMsg copies.
namespace router {

class ReceiverHub {
public:
    static constexpr uint8_t kChannel = 1;

    // Loads bindings; starts the radio only when at least one slot has a
    // receiver, so BLE-only setups never pay for Wi-Fi coexistence.
    esp_err_t begin();
    // Starts the radio if needed (before the first bind).
    esp_err_t ensure_radio();
    bool radio_up() const { return dongle_radio::started(); }
    uint32_t epoch() const { return counter_.epoch(); }
    void router_mac(uint8_t out[6]) const { dongle_radio::station_mac(out); }

    void bind(int slot, const slots::ReceiverBinding& binding);
    // Tells the receiver to forget its key (best effort) and drops the link.
    void unbind(int slot);
    // The slot store exchanged two records: rebind both links under their new
    // slot numbers (no unbind frame; the receivers do not notice).
    void swap(int a, int b);
    void set_tx_level(int slot, uint8_t level);
    bool bound(int slot) const;
    int slot_of(const uint8_t mac[6]) const;

    // The active slot's receiver gets input; all others are held released.
    void select(int slot);
    int selected() const { return selected_; }
    void apply(const PipelineOutput& out, uint32_t t_us);

    struct RxResult {
        int slot = -1;
        bool status = false;  // an authenticated status arrived
        bool leds_changed = false;
        uint8_t leds = 0;
    };
    RxResult on_radio_rx(const RadioData& data, uint32_t now_ms);
    // t_us: when the radio reported it.
    void on_radio_sent(const RadioData& data, uint32_t now_ms, uint32_t t_us);
    // Input went to the active slot, whichever kind it is: heartbeats to dozing
    // receivers give way for a while (Bluetooth shares the radio too).
    void note_activity(uint32_t now_ms);

    // Sends whatever is due.
    void pump(uint32_t now_ms);
    uint32_t next_deadline_ms(uint32_t now_ms) const;

    bool online(int slot, uint32_t now_ms) const;
    // Slots whose online state changed since the last call (bit per slot).
    uint32_t take_presence_changes(uint32_t now_ms);

    void write(JsonWriter& w, uint32_t now_ms) const;
    // Fixes the rate to the active receiver (1, 6, 12 or 24 Mbit/s), or 0 to
    // choose it by itself, for comparing. Until the next boot.
    void force_rate(uint8_t mbps) { forced_mbps_ = mbps; }
    void write_stalls(JsonWriter& w, uint32_t now_ms) const;
    // Compact counters for a long-running log, with the stalls after the first
    // `since` (the newest few).
    void write_telemetry(JsonWriter& w, uint32_t now_ms, uint32_t since) const;
    void reset_stalls() { stalls_.reset(); }
    void reset_stats();

private:
    struct Link {
        bool bound = false;
        slots::ReceiverBinding binding;
        dongle_radio::Cipher cipher;
        dongle::ReplayGuard replay;
        dongle::DongleSender sender;
        dongle::RateControl rate;
        uint8_t applied_mbps = 1;
        bool online_reported = false;
        int8_t rssi = 0;
        uint32_t rx_frames = 0;
        uint32_t auth_failures = 0;
        uint32_t replays = 0;
        uint32_t stale = 0;  // authenticated, but not echoing our epoch
        uint32_t queue_full = 0;
        uint32_t sent_at_us = 0;
        uint32_t ack_max_us = 0;
        uint64_t ack_sum_us = 0;
        uint32_t ack_count = 0;
    };

    Link links_[kSlotCount];
    dongle_radio::FrameCounter counter_;
    int selected_ = -1;
    bool activity_any_ = false;
    uint32_t activity_ms_ = 0;  // last input for the active slot
    dongle::StallRecorder stalls_;
    uint8_t forced_mbps_ = 0;
    uint32_t unknown_frames_ = 0;
    // ingress -> radio for input changes on the selected receiver
    uint32_t input_since_us_ = 0;
    bool input_pending_ = false;
    uint32_t input_count_ = 0;
    uint32_t input_max_us_ = 0;
    uint64_t input_sum_us_ = 0;
};

}  // namespace router
