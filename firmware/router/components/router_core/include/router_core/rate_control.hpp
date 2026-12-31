#pragma once

#include <cstddef>
#include <cstdint>

#include "router_core/dongle_protocol.hpp"

// Picks the radio rate for frames to the active receiver. Pure logic.
//
// A faster rate means a shorter frame, so less waiting for everything else,
// but less range. It steps up only while the receiver's chip is cool enough,
// one rate at a time, and keeps a step only if frames got no more lossy and
// really were quicker. A step that failed is left alone for a while.
namespace router::dongle {

class RateControl {
public:
    // Mbit/s. The first is ESP-NOW's default and has the longest range.
    static constexpr uint8_t kMbps[] = {1, 6, 12, 24};
    static constexpr size_t kLevels = sizeof(kMbps);
    static constexpr int kStepUpBelowC = 80;
    static constexpr int kStepDownAtC = 85;
    static constexpr uint32_t kWindow = 256;         // frames per decision
    static constexpr uint32_t kMostLost = 2;         // per window
    static constexpr uint32_t kHotStepMs = 10000;    // let a step down take effect
    static constexpr uint32_t kRetryMs = 60000;      // a failed step, doubling
    static constexpr uint32_t kMostRetryMs = 1920000;

    size_t level() const { return level_; }
    uint8_t mbps() const { return kMbps[level_]; }
    uint32_t steps_up() const { return ups_; }
    uint32_t steps_down() const { return downs_; }

    // The receiver's chip temperature, from its status.
    void on_temperature(int8_t temp_c, uint32_t now_ms) {
        temp_c_ = temp_c;
        if (temp_c != kNoTemperature && temp_c >= kStepDownAtC && level_ > 0 &&
            (!hot_ || static_cast<int32_t>(now_ms - (hot_ms_ + kHotStepMs)) >= 0)) {
            hot_ = true;
            hot_ms_ = now_ms;
            move(level_ - 1);
        } else if (temp_c < kStepUpBelowC) {
            hot_ = false;
        }
    }

    // A frame sent at level(): did it arrive, and how long did the radio take.
    void on_result(bool delivered, uint32_t radio_us, uint32_t now_ms) {
        ++frames_;
        if (delivered) {
            sum_us_ += radio_us;
        } else if (++lost_ > kMostLost) {
            if (level_ > 0) {
                fail(now_ms);
            } else {
                start_window();
            }
            return;
        }
        if (frames_ < kWindow) {
            return;
        }
        const uint32_t mean = static_cast<uint32_t>(sum_us_ / (frames_ - lost_));
        if (trial_) {
            trial_ = false;
            if (mean >= before_us_) {  // no quicker: not worth the range
                fail(now_ms);
                return;
            }
            wait_ms_[level_] = 0;
        }
        const bool cool = temp_c_ != kNoTemperature && temp_c_ < kStepUpBelowC;
        const size_t next = level_ + 1;
        if (cool && next < kLevels &&
            (wait_ms_[next] == 0 || static_cast<int32_t>(now_ms - (failed_ms_[next] + wait_ms_[next])) >= 0)) {
            before_us_ = mean;
            move(next);
            trial_ = true;
            return;
        }
        start_window();
    }

private:
    void start_window() {
        frames_ = lost_ = 0;
        sum_us_ = 0;
    }
    void move(size_t level) {
        ++(level > level_ ? ups_ : downs_);
        level_ = level;
        trial_ = false;
        start_window();
    }
    void fail(uint32_t now_ms) {
        const uint32_t wait = wait_ms_[level_] == 0 ? kRetryMs : wait_ms_[level_] * 2;
        wait_ms_[level_] = wait < kMostRetryMs ? wait : kMostRetryMs;
        failed_ms_[level_] = now_ms;
        move(level_ - 1);
    }

    size_t level_ = 0;
    int8_t temp_c_ = kNoTemperature;
    bool hot_ = false;
    uint32_t hot_ms_ = 0;
    uint32_t frames_ = 0;
    uint32_t lost_ = 0;
    uint64_t sum_us_ = 0;
    bool trial_ = false;      // the first window after a step up
    uint32_t before_us_ = 0;  // mean before that step
    uint32_t wait_ms_[kLevels] = {};
    uint32_t failed_ms_[kLevels] = {};
    uint32_t ups_ = 0;
    uint32_t downs_ = 0;
};

}  // namespace router::dongle
