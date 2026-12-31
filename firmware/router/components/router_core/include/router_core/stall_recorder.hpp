#pragma once

#include <cstddef>
#include <cstdint>

// Finds hitches: input for the active receiver that took too long to reach it,
// and what was going on meanwhile. Pure logic; the ReceiverHub feeds it.
namespace router::dongle {

struct Stall {
    uint32_t at_ms = 0;     // when it ended
    uint32_t us = 0;        // oldest input's arrival -> radio acknowledged it
    uint32_t loop_us = 0;   // longest the router loop left an event waiting
    uint32_t radio_us = 0;  // longest single frame, handed over -> result
    uint16_t lost = 0;      // frames to the active receiver the radio gave up on
    uint8_t others = 0;     // slots (bit per slot) whose frames shared the radio
};

struct Timing {
    uint32_t count = 0;
    uint32_t max_us = 0;
    uint64_t sum_us = 0;
    void add(uint32_t us) {
        ++count;
        sum_us += us;
        max_us = us > max_us ? us : max_us;
    }
    uint32_t mean_us() const { return count == 0 ? 0 : static_cast<uint32_t>(sum_us / count); }
};

class StallRecorder {
public:
    static constexpr uint32_t kThresholdUs = 30000;  // about where a hitch is felt
    static constexpr size_t kDepth = 24;
    // Upper edges of the delivery histogram; a last bucket holds the rest.
    static constexpr uint32_t kEdgesUs[] = {4000, 8000, 15000, 30000, 60000, 120000};
    static constexpr size_t kBuckets = sizeof(kEdgesUs) / sizeof(kEdgesUs[0]) + 1;
    // Pauses between two mouse reports. Longer ones mean the mouse stopped.
    static constexpr uint32_t kGapEdgesUs[] = {15000, 30000, 60000, 120000};
    static constexpr size_t kGaps = sizeof(kGapEdgesUs) / sizeof(kGapEdgesUs[0]) - 1;

    // Input for the active receiver, received by USB at t_us and handled now.
    void on_input(uint32_t t_us, uint32_t now_us, bool motion) {
        if (motion) {
            if (motion_any_) {
                const uint32_t gap = t_us - motion_us_;
                for (size_t i = 0; i < kGaps; ++i) {
                    if (gap >= kGapEdgesUs[i] && gap < kGapEdgesUs[i + 1]) {
                        ++gaps_[i];
                    }
                }
            }
            motion_any_ = true;
            motion_us_ = t_us;
        }
        if (!waiting_) {
            if (!in_flight_) {
                begin();
            }
            waiting_ = true;
            waiting_us_ = t_us;
        }
        note_loop(now_us - t_us);
    }

    // A frame to the active receiver was handed to the radio.
    void on_active_sent(uint32_t now_us) {
        sent_us_ = now_us;
        if (in_flight_) {  // the last one's result never came
            ++current_.lost;
            waiting_ = false;
        } else if (waiting_) {
            waiting_ = false;
            in_flight_ = true;
            in_flight_us_ = waiting_us_;
        }
    }

    // Its result: t_us from the radio callback, now_us when the loop saw it.
    void on_active_result(bool delivered, uint32_t t_us, uint32_t now_us, uint32_t now_ms) {
        if (!in_flight_) {
            return;
        }
        note_loop(now_us - t_us);
        const uint32_t radio_us = t_us - sent_us_;
        radio.add(radio_us);
        current_.radio_us = radio_us > current_.radio_us ? radio_us : current_.radio_us;
        in_flight_ = false;
        if (!delivered) {
            ++current_.lost;
            waiting_ = true;  // its input is owed again, and is the oldest
            waiting_us_ = in_flight_us_;
            return;
        }
        const uint32_t us = t_us - in_flight_us_;
        size_t bucket = 0;
        while (bucket + 1 < kBuckets && us >= kEdgesUs[bucket]) {
            ++bucket;
        }
        ++buckets_[bucket];
        max_us_ = us > max_us_ ? us : max_us_;
        if (us >= kThresholdUs) {
            current_.at_ms = now_ms;
            current_.us = us;
            log_[count_ % kDepth] = current_;
            ++count_;
        }
        begin();
    }

    // Another slot's frame is with the radio (or no longer is).
    void on_other(int slot, bool in_flight) {
        const uint8_t bit = static_cast<uint8_t>(1u << slot);
        busy_ = static_cast<uint8_t>(in_flight ? busy_ | bit : busy_ & ~bit);
        current_.others = static_cast<uint8_t>(current_.others | busy_);
    }

    // The active slot changed: what was waiting is no longer owed.
    void on_select() {
        waiting_ = in_flight_ = motion_any_ = false;
        busy_ = 0;
        begin();
    }

    void reset() { *this = StallRecorder{}; }

    Timing loop;   // event posted -> handled by the router loop
    Timing seal;   // encrypting a frame
    Timing send;   // the call that hands it to the radio
    Timing radio;  // handed over -> result, active receiver

    uint32_t count() const { return count_; }
    uint32_t max_us() const { return max_us_; }
    uint32_t bucket(size_t i) const { return buckets_[i]; }
    uint32_t gap(size_t i) const { return gaps_[i]; }
    size_t size() const { return count_ < kDepth ? count_ : kDepth; }
    // 0 = oldest kept.
    const Stall& at(size_t i) const { return log_[(count_ - size() + i) % kDepth]; }

private:
    void begin() {
        current_ = Stall{};
        current_.others = busy_;
    }
    void note_loop(uint32_t us) {
        loop.add(us);
        current_.loop_us = us > current_.loop_us ? us : current_.loop_us;
    }

    Stall log_[kDepth];
    Stall current_;
    uint32_t count_ = 0;
    uint32_t max_us_ = 0;
    uint32_t buckets_[kBuckets] = {};
    uint32_t gaps_[kGaps] = {};
    bool waiting_ = false;  // input not yet in a frame, oldest at waiting_us_
    uint32_t waiting_us_ = 0;
    bool in_flight_ = false;  // a frame with input is out, its oldest at in_flight_us_
    uint32_t in_flight_us_ = 0;
    uint32_t sent_us_ = 0;
    bool motion_any_ = false;
    uint32_t motion_us_ = 0;
    uint8_t busy_ = 0;
};

}  // namespace router::dongle
