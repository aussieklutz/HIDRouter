#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "router_core/hid_types.hpp"

namespace router {

enum class ReportKind : uint8_t { kKeyboard, kMouse, kConsumer };

struct OutgoingReport {
    ReportKind kind = ReportKind::kKeyboard;
    KeyboardState keyboard;
    MouseSample mouse;
    uint16_t consumer = 0;
    uint32_t ingress_us = 0;  // when the oldest input folded into this report arrived
};

struct SchedulerStats {
    uint32_t keyboard_overwritten = 0;  // keyboard queue full, newest replaced last
    uint32_t mouse_merged = 0;          // samples folded into an existing frame
    uint32_t mouse_frames_overwritten = 0;
    uint32_t mouse_deadline_sends = 0;  // frames sent early because they hit the 16 ms hold limit
    uint32_t max_depth = 0;
};

// Orders outgoing BLE reports and keeps latency bounded.
//
// - Keyboard and consumer state changes are queued in order and never dropped
//   (on overflow the newest state replaces the last queued one).
// - Mouse motion is accumulated into the newest frame; a button change starts a
//   new frame so clicks are preserved. Accumulated motion is never held back:
//   it drains whenever a token is free, and a frame that has waited
//   kMouseMaxHoldUs (16 ms) jumps the queue, so moving motion reaches the host
//   at 60 Hz or better. This is a drain guarantee, not a heartbeat: frames only
//   exist when motion or a button change is pending, so an idle mouse sends nothing.
// - Otherwise items leave in arrival order across all three kinds (Ctrl+click
//   stays Ctrl+click).
// - A token bucket refilled per connection interval limits how much is handed
//   to the controller, so a slow link coalesces instead of building a backlog.
//   The budget always leaves room for 60 Hz mouse plus keyboard traffic.
class ReportScheduler {
public:
    static constexpr size_t kKeyboardDepth = 32;
    static constexpr size_t kConsumerDepth = 8;
    static constexpr size_t kMouseDepth = 8;
    static constexpr uint32_t kMouseMaxHoldUs = 16000;
    static constexpr uint32_t kMinMouseRateHz = 60;

    void reset(uint32_t now_us);
    void set_interval_us(uint32_t interval_us);
    void set_reports_per_interval(uint32_t count);
    uint32_t reports_per_interval() const { return per_interval_; }
    void set_mouse_limit(int32_t limit) { mouse_limit_ = limit; }

    void push_keyboard(const KeyboardState& state, uint32_t now_us);
    void push_consumer(uint16_t usage, uint32_t now_us);
    void push_mouse(const MouseSample& sample, uint32_t now_us);

    bool pending() const { return depth() > 0; }
    size_t depth() const { return keyboard_.size + consumer_.size + mouse_.size; }

    // Pops the next report if a token is available.
    bool pop(uint32_t now_us, OutgoingReport* out);
    // Returns a report that could not be sent (controller out of buffers) to
    // the front of its queue and gives the token back.
    void unpop(const OutgoingReport& report);

    const SchedulerStats& stats() const { return stats_; }

private:
    template <typename T, size_t N>
    struct Ring {
        std::array<T, N> items = {};
        size_t head = 0;
        size_t size = 0;
        bool full() const { return size == N; }
        T& front() { return items[head]; }
        T& back() { return items[(head + size - 1) % N]; }
        void push_back(const T& v) {
            items[(head + size) % N] = v;
            ++size;
        }
        void push_front(const T& v) {
            head = (head + N - 1) % N;
            items[head] = v;
            ++size;
        }
        void pop_front() {
            head = (head + 1) % N;
            --size;
        }
    };
    struct Item {
        uint32_t seq = 0;
        OutgoingReport report;
    };

    void refill(uint32_t now_us);
    void note_depth();
    void apply_budget();

    Ring<Item, kKeyboardDepth> keyboard_;
    Ring<Item, kConsumerDepth> consumer_;
    Ring<Item, kMouseDepth> mouse_;
    uint32_t next_seq_ = 1;
    uint32_t interval_us_ = 15000;
    uint32_t requested_per_interval_ = 3;
    uint32_t per_interval_ = 3;
    int32_t mouse_limit_ = 32767;
    // Tokens in units of 1/1000 of a report.
    uint32_t tokens_milli_ = 0;
    uint32_t last_refill_us_ = 0;
    SchedulerStats stats_;
};

}  // namespace router
