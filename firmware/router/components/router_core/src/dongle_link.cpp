#include "router_core/dongle_link.hpp"

#include <algorithm>

namespace router::dongle {

namespace {

bool reached(uint32_t now_ms, uint32_t deadline_ms) {
    return static_cast<int32_t>(now_ms - deadline_ms) >= 0;
}

constexpr int32_t kMotionCap = 4 * 32767;  // never let a backlog grow into a lurch

int32_t clamp_add(int32_t a, int32_t b) {
    return std::clamp(a + b, -kMotionCap, kMotionCap);
}

template <typename T>
T take(int32_t* accumulator, int32_t limit) {
    const int32_t part = std::clamp(*accumulator, -limit, limit);
    *accumulator -= part;
    return static_cast<T>(part);
}

}  // namespace

// ---- DongleSender ------------------------------------------------------------

void DongleSender::reset() {
    const SenderTiming timing = timing_;
    *this = DongleSender(timing);
}

void DongleSender::set_selected(bool selected) {
    if (selected_ == selected) {
        return;
    }
    selected_ = selected;
    retry_wait_ = false;  // an offline receiver may be backing off for seconds
    consecutive_losses_ = 0;
    release_all();
}

void DongleSender::set_keyboard(const KeyboardState& keyboard) {
    if (selected_ && keyboard != held_.keyboard) {
        held_.keyboard = keyboard;
        queue_.push(held_);
        dirty_ = true;
        important_ = true;
    }
}

void DongleSender::set_buttons(uint8_t buttons) {
    if (selected_ && buttons != held_.buttons) {
        held_.buttons = buttons;
        queue_.push(held_);
        dirty_ = true;
        important_ = true;
    }
}

void DongleSender::set_consumer(uint16_t consumer) {
    if (selected_ && consumer != held_.consumer) {
        held_.consumer = consumer;
        queue_.push(held_);
        dirty_ = true;
        important_ = true;
    }
}

void DongleSender::add_motion(const MouseSample& sample) {
    if (!selected_) {
        return;
    }
    dx_ = clamp_add(dx_, sample.x);
    dy_ = clamp_add(dy_, sample.y);
    wheel_ = clamp_add(wheel_, sample.wheel);
    pan_ = clamp_add(pan_, sample.pan);
}

void DongleSender::release_all() {
    // Pending transitions no longer matter: the receiver goes straight to released.
    held_ = HeldState{};
    queue_.clear();
    in_flight_queued_ = false;
    drop_motion();
    dirty_ = true;
    important_ = true;
    // A frame already in flight may still carry motion; it is not added back.
    in_flight_msg_.dx = in_flight_msg_.dy = 0;
    in_flight_msg_.wheel = in_flight_msg_.pan = 0;
}

void DongleSender::set_peer_epoch(uint32_t epoch) {
    if (epoch != peer_epoch_) {
        peer_epoch_ = epoch;
        dirty_ = true;  // a frame the receiver will accept, as soon as possible
        important_ = true;
    }
}

void DongleSender::set_identity(uint8_t slot, uint8_t color) {
    if (slot != slot_ || color != color_) {
        slot_ = slot;
        color_ = color;
        dirty_ = true;
        important_ = true;
    }
}

void DongleSender::set_tx_dbm(uint8_t dbm) {
    if (dbm != tx_dbm_) {
        tx_dbm_ = dbm;
        dirty_ = true;
        important_ = true;
    }
}

void DongleSender::drop_motion() {
    dx_ = dy_ = wheel_ = pan_ = 0;
}

bool DongleSender::poll(uint32_t now_ms, StateMessage* out) {
    if (in_flight_) {
        if (!reached(now_ms, in_flight_since_ms_ + timing_.ack_timeout_ms)) {
            return false;
        }
        ++stats_.ack_timeouts;
        lost(now_ms);
    }
    if (retry_wait_ && !reached(now_ms, retry_at_ms_)) {
        return false;
    }
    if (held_back(now_ms)) {
        return false;
    }
    const uint32_t refresh = held()                       ? timing_.held_refresh_ms
                             : !selected_ && peer_dozing() ? timing_.doze_refresh_ms
                                                           : timing_.idle_refresh_ms;
    const bool due = dirty_ || !queue_.empty() || motion_pending() || !sent_any_ ||
                     reached(now_ms, last_frame_ms_ + refresh);
    if (!due) {
        return false;
    }
    StateMessage msg;
    msg.selected = selected_;
    msg.echo_epoch = peer_epoch_;
    msg.slot = slot_;
    msg.color = color_;
    msg.tx_dbm = tx_dbm_;
    in_flight_queued_ = !queue_.empty();
    const HeldState& state = in_flight_queued_ ? queue_.front() : held_;
    msg.keyboard = state.keyboard;
    msg.buttons = state.buttons;
    msg.consumer = state.consumer;
    msg.dx = take<int16_t>(&dx_, 32767);
    msg.dy = take<int16_t>(&dy_, 32767);
    msg.wheel = take<int8_t>(&wheel_, 127);
    msg.pan = take<int8_t>(&pan_, 127);

    in_flight_ = true;
    in_flight_important_ = important_ || in_flight_queued_ || msg.has_motion();
    important_ = false;
    in_flight_msg_ = msg;
    in_flight_since_ms_ = now_ms;
    last_frame_ms_ = now_ms;
    sent_any_ = true;
    dirty_ = false;
    retry_wait_ = false;
    ++stats_.frames;
    *out = msg;
    return true;
}

void DongleSender::on_send_result(bool delivered, uint32_t now_ms) {
    if (!in_flight_) {
        return;  // late result for a frame already written off
    }
    if (!delivered) {
        lost(now_ms);
        return;
    }
    in_flight_ = false;
    consecutive_losses_ = 0;
    ++stats_.acked;
    if (in_flight_queued_) {
        queue_.pop();
        in_flight_queued_ = false;
    }
}

void DongleSender::lost(uint32_t now_ms) {
    in_flight_ = false;
    ++stats_.lost;
    important_ = important_ || in_flight_important_;  // a lost frame's content is still owed
    if (peer_dozing() && heard(now_ms)) {
        // It is asleep between wake windows, not out of range: keep everything
        // and try again before its window closes.
        dx_ = clamp_add(dx_, in_flight_msg_.dx);
        dy_ = clamp_add(dy_, in_flight_msg_.dy);
        wheel_ = clamp_add(wheel_, in_flight_msg_.wheel);
        pan_ = clamp_add(pan_, in_flight_msg_.pan);
        dirty_ = true;
        retry_at_ms_ = now_ms + timing_.doze_retry_ms;
        retry_wait_ = true;
        return;
    }
    if (consecutive_losses_ < 255) {
        ++consecutive_losses_;
    }
    if (consecutive_losses_ >= timing_.drop_motion_after) {
        if (motion_pending() || in_flight_msg_.has_motion()) {
            ++stats_.motion_dropped;
        }
        drop_motion();
    } else {
        dx_ = clamp_add(dx_, in_flight_msg_.dx);
        dy_ = clamp_add(dy_, in_flight_msg_.dy);
        wheel_ = clamp_add(wheel_, in_flight_msg_.wheel);
        pan_ = clamp_add(pan_, in_flight_msg_.pan);
    }
    dirty_ = true;
    const uint32_t shift = std::min<uint32_t>(consecutive_losses_ - 1u, 12u);
    const uint32_t longest = !selected_ && !heard(now_ms) ? timing_.offline_probe_ms : timing_.max_retry_ms;
    retry_at_ms_ = now_ms + std::min(timing_.retry_ms << shift, longest);
    retry_wait_ = true;
}

bool DongleSender::heard(uint32_t now_ms) const {
    return heard_any_ && !reached(now_ms, last_heard_ms_ + timing_.offline_after_ms);
}

void DongleSender::note_heard(uint32_t now_ms) {
    if (!heard(now_ms)) {  // it is back: stop backing off
        retry_wait_ = false;
        consecutive_losses_ = 0;
    }
    heard_any_ = true;
    last_heard_ms_ = now_ms;
}

bool DongleSender::held_back(uint32_t now_ms) const {
    return background_ && !selected_ && (!heard(now_ms) || (peer_dozing() && !urgent()));
}

void DongleSender::on_status(const StatusMessage& status, uint32_t now_ms) {
    status_ = status;
    has_status_ = true;
    last_status_ms_ = now_ms;
    note_heard(now_ms);
    ++stats_.statuses;
}

bool DongleSender::online(uint32_t now_ms) const {
    return has_status_ && !reached(now_ms, last_status_ms_ + timing_.offline_after_ms);
}

uint32_t DongleSender::next_deadline_ms(uint32_t now_ms) const {
    auto until = [now_ms](uint32_t deadline) -> uint32_t {
        const int32_t delta = static_cast<int32_t>(deadline - now_ms);
        return delta <= 0 ? 0u : static_cast<uint32_t>(delta);
    };
    if (in_flight_) {
        return until(in_flight_since_ms_ + timing_.ack_timeout_ms);
    }
    if (retry_wait_ && !reached(now_ms, retry_at_ms_)) {
        return until(retry_at_ms_);
    }
    if (held_back(now_ms)) {
        return timing_.offline_after_ms;  // until it is heard, or the active slot goes quiet
    }
    if (dirty_ || !queue_.empty() || motion_pending() || !sent_any_) {
        return 0;
    }
    const uint32_t refresh = held()                       ? timing_.held_refresh_ms
                             : !selected_ && peer_dozing() ? timing_.doze_refresh_ms
                                                           : timing_.idle_refresh_ms;
    return until(last_frame_ms_ + refresh);
}

// ---- ReceiverCore ------------------------------------------------------------

void ReceiverCore::reset() {
    const ReceiverTiming timing = timing_;
    const uint16_t releases = hold_releases_;
    const uint32_t epoch = epoch_;
    const bool dozing = status_.dozing;
    // What the computer last received survives, so anything held is released
    // by the next flush.
    const HeldState sent = sent_;
    *this = ReceiverCore(timing);
    hold_releases_ = releases;
    epoch_ = epoch;
    sent_ = sent;
    status_.dozing = dozing;  // the radio's actual state; the firmware changes it
}

void ReceiverCore::release() {
    held_ = HeldState{};
    out_.clear();
    dx_ = dy_ = wheel_ = pan_ = 0;
}

void ReceiverCore::advance() {
    while (!out_.empty() && out_.front() == sent_) {
        out_.pop();
    }
}

void ReceiverCore::note_router_epoch(uint32_t epoch) {
    if (epoch != router_epoch_) {
        router_epoch_ = epoch;
        status_dirty_ = true;
    }
}

bool ReceiverCore::on_state(const StateMessage& state, uint32_t now_ms) {
    if (state.echo_epoch != epoch_) {
        return false;
    }
    heard_ = true;
    last_state_ms_ = now_ms;
    const bool was_selected = selected_;
    selected_ = state.selected;
    if (state.slot != 0) {
        slot_ = state.slot;
        color_ = state.color;
    }
    if (state.tx_dbm != 0) {
        tx_dbm_ = state.tx_dbm;
    }
    if (!state.selected) {
        // Only the active slot's receiver may hold anything.
        release();
        return true;
    }
    for (uint8_t key : state.keyboard.keys) {
        if (key != 0 && !held_.keyboard.contains(key)) {
            wake_request_ = true;
        }
    }
    if ((state.buttons & ~held_.buttons) != 0) {
        wake_request_ = true;
    }
    HeldState next;
    next.keyboard = state.keyboard;
    next.buttons = state.buttons;
    next.consumer = state.consumer;
    if (!was_selected || next != held_ || state.has_motion()) {
        activity_ms_ = now_ms;  // someone is using this computer: stay awake
    }
    if (next != held_) {
        held_ = next;
        out_.push(held_);
        advance();
    }
    dx_ = clamp_add(dx_, state.dx);
    dy_ = clamp_add(dy_, state.dy);
    wheel_ = clamp_add(wheel_, state.wheel);
    pan_ = clamp_add(pan_, state.pan);
    return true;
}

bool ReceiverCore::engaged(uint32_t now_ms) const {
    if (held() || !out_.empty() || dx_ != 0 || dy_ != 0 || wheel_ != 0 || pan_ != 0 || !(held_ == sent_)) {
        return true;  // still something to hand to USB
    }
    return selected_ && router_online(now_ms) && status_.usb_mounted && !status_.usb_suspended &&
           !reached(now_ms, activity_ms_ + timing_.idle_doze_ms);
}

bool ReceiverCore::wants_doze(uint32_t now_ms) const {
    return !engaged(now_ms) && reached(now_ms, engaged_ms_ + timing_.doze_after_ms);
}

void ReceiverCore::set_radio_info(int8_t temp_c, uint8_t tx_dbm) {
    if (status_.tx_dbm != tx_dbm) {
        status_dirty_ = true;  // the router shows it; let it know promptly
    }
    status_.temp_c = temp_c;  // rides along with the next status
    status_.tx_dbm = tx_dbm;
}

void ReceiverCore::set_dozing(bool dozing) {
    if (status_.dozing != dozing) {
        status_.dozing = dozing;
        status_dirty_ = true;  // the router changes its retry spacing on this
    }
}

void ReceiverCore::tick(uint32_t now_ms) {
    if (engaged(now_ms)) {
        engaged_ms_ = now_ms;
    }
    const bool anything = held() || dx_ != 0 || dy_ != 0 || wheel_ != 0 || pan_ != 0;
    if (anything && reached(now_ms, last_state_ms_ + timing_.hold_timeout_ms)) {
        release();
        ++hold_releases_;
        status_dirty_ = true;
    }
}

bool ReceiverCore::router_online(uint32_t now_ms) const {
    const uint32_t lost_ms = status_.dozing ? timing_.router_lost_dozing_ms : timing_.router_lost_ms;
    return heard_ && !reached(now_ms, last_state_ms_ + lost_ms);
}

uint32_t ReceiverCore::next_deadline_ms(uint32_t now_ms) const {
    uint32_t wait = timing_.status_interval_ms;
    auto consider = [&](uint32_t deadline) {
        const int32_t delta = static_cast<int32_t>(deadline - now_ms);
        wait = std::min<uint32_t>(wait, delta <= 0 ? 0u : static_cast<uint32_t>(delta));
    };
    if (held() || dx_ != 0 || dy_ != 0 || wheel_ != 0 || pan_ != 0) {
        consider(last_state_ms_ + timing_.hold_timeout_ms);
    }
    consider(last_status_ms_ + (status_dirty_ ? timing_.status_min_gap_ms : timing_.status_interval_ms));
    return wait;
}

bool ReceiverCore::pending_keyboard(KeyboardState* out) const {
    if (target().keyboard == sent_.keyboard) {
        return false;
    }
    *out = target().keyboard;
    return true;
}

void ReceiverCore::keyboard_sent(const KeyboardState& sent) {
    sent_.keyboard = sent;
    advance();
}

bool ReceiverCore::pending_mouse(int32_t limit, MouseOut* out) const {
    const uint8_t buttons = target().buttons;
    if (buttons == sent_.buttons && dx_ == 0 && dy_ == 0 && wheel_ == 0 && pan_ == 0) {
        return false;
    }
    MouseOut m;
    m.buttons = buttons;
    m.x = static_cast<int16_t>(std::clamp(dx_, -limit, limit));
    m.y = static_cast<int16_t>(std::clamp(dy_, -limit, limit));
    m.wheel = static_cast<int8_t>(std::clamp<int32_t>(wheel_, -127, 127));
    m.pan = static_cast<int8_t>(std::clamp<int32_t>(pan_, -127, 127));
    *out = m;
    return true;
}

void ReceiverCore::mouse_sent(const MouseOut& sent) {
    sent_.buttons = sent.buttons;
    dx_ -= sent.x;
    dy_ -= sent.y;
    wheel_ -= sent.wheel;
    pan_ -= sent.pan;
    advance();
}

bool ReceiverCore::pending_consumer(uint16_t* out) const {
    if (target().consumer == sent_.consumer) {
        return false;
    }
    *out = target().consumer;
    return true;
}

void ReceiverCore::consumer_sent(uint16_t sent) {
    sent_.consumer = sent;
    advance();
}

bool ReceiverCore::take_wake_request() {
    const bool wake = wake_request_;
    wake_request_ = false;
    return wake;
}

void ReceiverCore::set_usb(uint8_t leds, bool mounted, bool suspended, bool remote_wakeup) {
    if (status_.leds != leds || status_.usb_mounted != mounted || status_.usb_suspended != suspended ||
        status_.remote_wakeup != remote_wakeup) {
        status_.leds = leds;
        status_.usb_mounted = mounted;
        status_.usb_suspended = suspended;
        status_.remote_wakeup = remote_wakeup;
        status_dirty_ = true;
    }
}

bool ReceiverCore::poll_status(uint32_t now_ms, StatusMessage* out) {
    const bool due = !status_sent_any_ ||
                     (status_dirty_ && reached(now_ms, last_status_ms_ + timing_.status_min_gap_ms)) ||
                     reached(now_ms, last_status_ms_ + timing_.status_interval_ms);
    if (!due) {
        return false;
    }
    status_.hold_releases = hold_releases_;
    status_.echo_epoch = router_epoch_;
    *out = status_;
    status_dirty_ = false;
    status_sent_any_ = true;
    last_status_ms_ = now_ms;
    return true;
}

}  // namespace router::dongle
