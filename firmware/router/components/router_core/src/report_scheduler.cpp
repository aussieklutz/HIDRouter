#include "router_core/report_scheduler.hpp"

#include <algorithm>

namespace router {

namespace {

int32_t take(int32_t* value, int32_t limit) {
    const int32_t taken = std::max(-limit, std::min(limit, *value));
    *value -= taken;
    return taken;
}

}  // namespace

void ReportScheduler::set_interval_us(uint32_t interval_us) {
    interval_us_ = interval_us == 0 ? 15000 : interval_us;
    apply_budget();
}

void ReportScheduler::set_reports_per_interval(uint32_t count) {
    requested_per_interval_ = count == 0 ? 1 : count;
    apply_budget();
}

void ReportScheduler::apply_budget() {
    // Mouse frames needed per interval to sustain kMinMouseRateHz, plus one
    // slot each for keyboard and consumer traffic in the same interval.
    const uint32_t mouse_per_interval =
        (interval_us_ * kMinMouseRateHz + 999999u) / 1000000u;
    per_interval_ = std::max(requested_per_interval_, mouse_per_interval + 2);
}

void ReportScheduler::reset(uint32_t now_us) {
    keyboard_ = {};
    consumer_ = {};
    mouse_ = {};
    next_seq_ = 1;
    tokens_milli_ = per_interval_ * 1000;
    last_refill_us_ = now_us;
}

void ReportScheduler::note_depth() {
    stats_.max_depth = std::max<uint32_t>(stats_.max_depth, static_cast<uint32_t>(depth()));
}

void ReportScheduler::push_keyboard(const KeyboardState& state, uint32_t now_us) {
    if (keyboard_.full()) {
        keyboard_.back().report.keyboard = state;
        ++stats_.keyboard_overwritten;
        return;
    }
    Item item;
    item.seq = next_seq_++;
    item.report.kind = ReportKind::kKeyboard;
    item.report.keyboard = state;
    item.report.ingress_us = now_us;
    keyboard_.push_back(item);
    note_depth();
}

void ReportScheduler::push_consumer(uint16_t usage, uint32_t now_us) {
    if (consumer_.full()) {
        consumer_.back().report.consumer = usage;
        return;
    }
    Item item;
    item.seq = next_seq_++;
    item.report.kind = ReportKind::kConsumer;
    item.report.consumer = usage;
    item.report.ingress_us = now_us;
    consumer_.push_back(item);
    note_depth();
}

void ReportScheduler::push_mouse(const MouseSample& sample, uint32_t now_us) {
    if (mouse_.size > 0 && mouse_.back().report.mouse.buttons == sample.buttons) {
        MouseSample& frame = mouse_.back().report.mouse;
        frame.x += sample.x;
        frame.y += sample.y;
        frame.wheel += sample.wheel;
        frame.pan += sample.pan;
        ++stats_.mouse_merged;
        return;
    }
    if (mouse_.full()) {
        MouseSample& frame = mouse_.back().report.mouse;
        frame.buttons = sample.buttons;
        frame.x += sample.x;
        frame.y += sample.y;
        frame.wheel += sample.wheel;
        frame.pan += sample.pan;
        ++stats_.mouse_frames_overwritten;
        return;
    }
    Item item;
    item.seq = next_seq_++;
    item.report.kind = ReportKind::kMouse;
    item.report.mouse = sample;
    item.report.ingress_us = now_us;
    mouse_.push_back(item);
    note_depth();
}

void ReportScheduler::refill(uint32_t now_us) {
    const uint32_t elapsed = now_us - last_refill_us_;
    last_refill_us_ = now_us;
    const uint64_t gained = static_cast<uint64_t>(elapsed) * per_interval_ * 1000 / interval_us_;
    const uint64_t capacity = static_cast<uint64_t>(per_interval_) * 2 * 1000;
    tokens_milli_ = static_cast<uint32_t>(std::min<uint64_t>(capacity, tokens_milli_ + gained));
}

bool ReportScheduler::pop(uint32_t now_us, OutgoingReport* out) {
    refill(now_us);
    if (!pending() || tokens_milli_ < 1000) {
        return false;
    }

    // Mouse motion that has waited kMouseMaxHoldUs goes first; otherwise the
    // oldest item across all three queues.
    int which = -1;
    uint32_t best = 0;
    if (mouse_.size > 0 && mouse_.front().report.mouse.has_motion() &&
        now_us - mouse_.front().report.ingress_us >= kMouseMaxHoldUs) {
        which = 2;
        ++stats_.mouse_deadline_sends;
    }
    auto consider = [&](int id, auto& ring) {
        if (ring.size > 0 && (which < 0 || static_cast<int32_t>(ring.front().seq - best) < 0)) {
            which = id;
            best = ring.front().seq;
        }
    };
    if (which < 0) {
        consider(0, keyboard_);
        consider(1, consumer_);
        consider(2, mouse_);
    }

    switch (which) {
        case 0:
            *out = keyboard_.front().report;
            keyboard_.pop_front();
            break;
        case 1:
            *out = consumer_.front().report;
            consumer_.pop_front();
            break;
        case 2: {
            Item& head = mouse_.front();
            *out = head.report;
            MouseSample& rest = head.report.mouse;
            out->mouse.x = take(&rest.x, mouse_limit_);
            out->mouse.y = take(&rest.y, mouse_limit_);
            out->mouse.wheel = take(&rest.wheel, 127);
            out->mouse.pan = take(&rest.pan, 127);
            // Keep the remainder of a large movement for the next report,
            // unless a newer frame exists (then fold it forward).
            if (!rest.has_motion()) {
                mouse_.pop_front();
            } else if (mouse_.size > 1) {
                MouseSample carry = rest;
                mouse_.pop_front();
                MouseSample& next = mouse_.front().report.mouse;
                next.x += carry.x;
                next.y += carry.y;
                next.wheel += carry.wheel;
                next.pan += carry.pan;
            }
            break;
        }
        default:
            return false;
    }
    tokens_milli_ -= 1000;
    return true;
}

void ReportScheduler::unpop(const OutgoingReport& report) {
    Item item;
    item.seq = 0;  // goes first
    item.report = report;
    switch (report.kind) {
        case ReportKind::kKeyboard:
            if (!keyboard_.full()) {
                keyboard_.push_front(item);
            }
            break;
        case ReportKind::kConsumer:
            if (!consumer_.full()) {
                consumer_.push_front(item);
            }
            break;
        case ReportKind::kMouse:
            if (mouse_.size > 0 && mouse_.front().report.mouse.buttons == report.mouse.buttons) {
                MouseSample& head = mouse_.front().report.mouse;
                head.x += report.mouse.x;
                head.y += report.mouse.y;
                head.wheel += report.mouse.wheel;
                head.pan += report.mouse.pan;
            } else if (!mouse_.full()) {
                mouse_.push_front(item);
            }
            break;
    }
    tokens_milli_ += 1000;
}

}  // namespace router
