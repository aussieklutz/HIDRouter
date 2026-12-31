#include "receivers.hpp"

#include <atomic>
#include <cstring>

#include "esp_log.h"
#include "esp_now.h"
#include "esp_timer.h"

namespace router {

namespace {

constexpr const char* kTag = "receivers";
constexpr const char* kEpochNamespace = "hidrtr_rf";

uint32_t now_us() {
    return static_cast<uint32_t>(esp_timer_get_time());
}

uint32_t clock_ms() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

// Results the radio still owes per peer. It reports them in order but does not
// say for which frame, so after a frame was written off its late result must
// not be taken for the next one's: every later result would then be off by one.
struct Owed {
    std::atomic<bool> used{false};
    uint8_t mac[6] = {};
    std::atomic<int> count{0};
    std::atomic<uint32_t> changed_ms{0};
};
Owed g_owed[ESP_NOW_MAX_TOTAL_PEER_NUM];
std::atomic<uint32_t> g_late_results{0};

Owed* owed_for(const uint8_t mac[6]) {
    for (Owed& owed : g_owed) {
        if (owed.used.load(std::memory_order_acquire) && std::memcmp(owed.mac, mac, 6) == 0) {
            return &owed;
        }
    }
    return nullptr;
}

// Router task only.
void track_results(const uint8_t mac[6]) {
    if (owed_for(mac) != nullptr) {
        return;
    }
    for (Owed& owed : g_owed) {
        if (!owed.used.load(std::memory_order_relaxed)) {
            std::memcpy(owed.mac, mac, 6);
            owed.used.store(true, std::memory_order_release);
            return;
        }
    }
}

esp_err_t send_counted(const uint8_t mac[6], const uint8_t* frame, size_t len) {
    constexpr uint32_t kLostForGoodMs = 2000;
    Owed* owed = owed_for(mac);
    if (owed != nullptr) {
        if (owed->count.load() > 0 && clock_ms() - owed->changed_ms.load() > kLostForGoodMs) {
            owed->count.store(0);
        }
        owed->changed_ms.store(clock_ms());
        owed->count.fetch_add(1);  // before the call: the result may beat its return
    }
    const esp_err_t err = dongle_radio::send(mac, frame, len);
    if (err != ESP_OK && owed != nullptr) {
        owed->count.fetch_sub(1);
    }
    return err;
}

// Wi-Fi task context: copy and hand over.
void radio_receive(const uint8_t mac[6], int rssi, const uint8_t* data, size_t len) {
    if (len > dongle::kMaxFrame) {
        return;
    }
    RouterMsg msg;
    msg.type = MsgType::kRadioRx;
    msg.t_us = now_us();
    std::memcpy(msg.radio.mac, mac, 6);
    msg.radio.rssi = static_cast<int8_t>(rssi);
    msg.radio.length = static_cast<uint8_t>(len);
    std::memcpy(msg.radio.frame, data, len);
    post(msg);
}

void radio_sent(const uint8_t mac[6], bool delivered) {
    if (Owed* owed = owed_for(mac)) {
        owed->changed_ms.store(clock_ms());
        if (owed->count.load() > 0 && owed->count.fetch_sub(1) > 1) {
            g_late_results.fetch_add(1);  // of a frame already written off
            return;
        }
    }
    RouterMsg msg;
    msg.type = MsgType::kRadioSent;
    msg.t_us = now_us();
    std::memcpy(msg.radio.mac, mac, 6);
    msg.radio.delivered = delivered;
    post(msg);
}

}  // namespace

esp_err_t ReceiverHub::begin() {
    esp_err_t err = counter_.begin(kEpochNamespace);
    if (err != ESP_OK) {
        return err;
    }
    bool any = false;
    for (int slot = 0; slot < kSlotCount; ++slot) {
        const slots::ReceiverBinding binding = slots::receiver(slot);
        if (binding.present) {
            any = true;
        }
    }
    if (!any) {
        return ESP_OK;
    }
    err = ensure_radio();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        const slots::ReceiverBinding binding = slots::receiver(slot);
        if (binding.present) {
            bind(slot, binding);
        }
    }
    return err;
}

esp_err_t ReceiverHub::ensure_radio() {
    return dongle_radio::start(kChannel, &radio_receive, &radio_sent);
}

void ReceiverHub::bind(int slot, const slots::ReceiverBinding& binding) {
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    Link& link = links_[slot];
    link.cipher.clear();
    link.bound = false;
    link.binding = binding;
    link.replay.reset();
    link.sender.reset();
    link.rate = dongle::RateControl{};
    link.applied_mbps = 0;  // whatever the peer was left at
    link.sender.set_selected(slot == selected_);
    link.online_reported = false;
    if (ensure_radio() != ESP_OK || !link.cipher.set_key(binding.key)) {
        ESP_LOGE(kTag, "slot %d: receiver link not started", slot + 1);
        return;
    }
    dongle_radio::add_peer(binding.mac);
    track_results(binding.mac);
    link.bound = true;
}

void ReceiverHub::swap(int a, int b) {
    if (a < 0 || a >= kSlotCount || b < 0 || b >= kSlotCount || a == b) {
        return;
    }
    const bool bound_a = links_[a].bound;
    const bool bound_b = links_[b].bound;
    const slots::ReceiverBinding binding_a = links_[a].binding;
    const slots::ReceiverBinding binding_b = links_[b].binding;
    for (int slot : {a, b}) {
        Link& link = links_[slot];
        link.cipher.clear();
        std::memset(&link.binding, 0, sizeof(link.binding));
        link.bound = false;
        link.sender.reset();
        link.online_reported = false;
    }
    if (selected_ == a) {
        selected_ = b;
    } else if (selected_ == b) {
        selected_ = a;
    }
    if (bound_b) {
        bind(a, binding_b);
    }
    if (bound_a) {
        bind(b, binding_a);
    }
}

void ReceiverHub::set_tx_level(int slot, uint8_t level) {
    if (slot >= 0 && slot < kSlotCount && level < dongle::kTxLevelCount) {
        links_[slot].binding.tx_level = level;  // the next frame carries it
    }
}

void ReceiverHub::unbind(int slot) {
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    Link& link = links_[slot];
    if (link.bound) {
        // One best-effort frame; the slot is cleared on our side regardless.
        uint8_t msg[dongle::kMaxMessage];
        const size_t len = dongle::encode_unbind(msg, sizeof(msg));
        uint8_t frame[dongle::kMaxFrame];
        const size_t frame_len =
            link.cipher.seal(counter_.next(dongle::Direction::kToReceiver), msg, len, frame, sizeof(frame));
        if (frame_len > 0) {
            send_counted(link.binding.mac, frame, frame_len);
        }
    }
    // The ESP-NOW peer entry stays: removing it now could drop the frame above.
    link.cipher.clear();
    std::memset(&link.binding, 0, sizeof(link.binding));
    link.bound = false;
    link.sender.reset();
    link.online_reported = false;
}

bool ReceiverHub::bound(int slot) const {
    return slot >= 0 && slot < kSlotCount && links_[slot].bound;
}

int ReceiverHub::slot_of(const uint8_t mac[6]) const {
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (links_[slot].bound && std::memcmp(links_[slot].binding.mac, mac, 6) == 0) {
            return slot;
        }
    }
    return -1;
}

void ReceiverHub::select(int slot) {
    if (slot == selected_) {
        return;
    }
    selected_ = slot;
    input_pending_ = false;
    stalls_.on_select();
    for (int i = 0; i < kSlotCount; ++i) {
        links_[i].sender.set_selected(i == slot);
    }
}

void ReceiverHub::apply(const PipelineOutput& out, uint32_t t_us) {
    if (selected_ < 0 || !links_[selected_].bound) {
        return;
    }
    dongle::DongleSender& sender = links_[selected_].sender;
    if (out.keyboard_changed) {
        sender.set_keyboard(out.keyboard);
    }
    if (out.consumer_changed) {
        sender.set_consumer(out.consumer);
    }
    if (out.mouse_changed) {
        sender.set_buttons(out.mouse.buttons);
        sender.add_motion(out.mouse);
    }
    if (out.keyboard_changed || out.consumer_changed || out.mouse_changed) {
        stalls_.on_input(t_us, now_us(), out.mouse_changed);
        if (!input_pending_) {
            input_pending_ = true;
            input_since_us_ = t_us;
        }
    }
}

void ReceiverHub::note_activity(uint32_t now_ms) {
    activity_any_ = true;
    activity_ms_ = now_ms;
}

ReceiverHub::RxResult ReceiverHub::on_radio_rx(const RadioData& data, uint32_t now_ms) {
    RxResult result;
    const int slot = slot_of(data.mac);
    if (slot < 0) {
        ++unknown_frames_;
        return result;
    }
    Link& link = links_[slot];
    dongle::Header header;
    if (!dongle::decode_header(data.frame, data.length, &header) ||
        header.direction != dongle::Direction::kToRouter) {
        ++link.auth_failures;
        return result;
    }
    if (!link.replay.would_accept(header.epoch, header.counter)) {
        ++link.replays;
        return result;
    }
    uint8_t msg[dongle::kMaxMessage];
    size_t msg_len = 0;
    if (!link.cipher.open(data.frame, data.length, &header, msg, sizeof(msg), &msg_len)) {
        ++link.auth_failures;
        return result;
    }
    link.replay.commit(header.epoch, header.counter);
    ++link.rx_frames;
    link.rssi = data.rssi;
    link.sender.note_heard(now_ms);
    link.sender.set_peer_epoch(header.epoch);
    result.slot = slot;
    dongle::StatusMessage status;
    if (dongle::decode_status(msg, msg_len, &status)) {
        if (status.echo_epoch != counter_.epoch()) {
            ++link.stale;  // from before our boot, or the receiver has not heard us yet
            return result;
        }
        const bool had = link.sender.has_status();
        const uint8_t before = link.sender.status().leds;
        link.sender.on_status(status, now_ms);
        link.rate.on_temperature(status.temp_c, now_ms);
        result.status = true;
        result.leds = status.leds;
        result.leds_changed = !had || before != status.leds;
    }
    return result;
}

void ReceiverHub::on_radio_sent(const RadioData& data, uint32_t now_ms, uint32_t t_us) {
    const int slot = slot_of(data.mac);
    if (slot < 0) {
        return;
    }
    Link& link = links_[slot];
    if (link.sender.in_flight() && data.delivered) {
        const uint32_t us = t_us - link.sent_at_us;
        link.ack_max_us = us > link.ack_max_us ? us : link.ack_max_us;
        link.ack_sum_us += us;
        ++link.ack_count;
    }
    if (slot == selected_ && link.sender.in_flight()) {
        stalls_.on_active_result(data.delivered, t_us, now_us(), now_ms);
        if (forced_mbps_ == 0 && link.applied_mbps == link.rate.mbps()) {
            link.rate.on_result(data.delivered, t_us - link.sent_at_us, now_ms);
        }
    }
    link.sender.on_send_result(data.delivered, now_ms);
    if (slot != selected_) {
        stalls_.on_other(slot, link.sender.in_flight());
    }
}

void ReceiverHub::pump(uint32_t now_ms) {
    if (!radio_up()) {
        return;
    }
    // A dozing receiver hears only in short wake windows, so reaching it takes
    // many tries. While the active slot is in use a burst of them would hold up
    // its input: the senders then go easy (DongleSender::set_background).
    constexpr uint32_t kActiveQuietMs = 2000;
    if (activity_any_ && static_cast<int32_t>(now_ms - (activity_ms_ + kActiveQuietMs)) >= 0) {
        activity_any_ = false;
    }
    const bool active_busy = activity_any_ || (selected_ >= 0 && links_[selected_].sender.held());
    for (int slot = 0; slot < kSlotCount; ++slot) {
        Link& link = links_[slot];
        if (!link.bound) {
            continue;
        }
        link.sender.set_identity(static_cast<uint8_t>(slot + 1), slots::color_index(slot));
        const uint8_t level = link.binding.tx_level < dongle::kTxLevelCount ? link.binding.tx_level
                                                                           : dongle::kTxLevelDefault;
        link.sender.set_tx_dbm(dongle::kTxLevelDbm[level]);
        link.sender.set_background(slot != selected_ && active_busy);
        dongle::StateMessage state;
        if (!link.sender.poll(now_ms, &state)) {
            continue;
        }
        uint8_t msg[dongle::kMaxMessage];
        const size_t len = dongle::encode_state(state, msg, sizeof(msg));
        uint8_t frame[dongle::kMaxFrame];
        const uint32_t seal_from_us = now_us();
        const size_t frame_len =
            link.cipher.seal(counter_.next(dongle::Direction::kToReceiver), msg, len, frame, sizeof(frame));
        // Only the awake, active receiver gets the faster rates: the others are
        // reached best at the one with the longest range.
        const uint8_t mbps = slot != selected_ || link.sender.peer_dozing() ? 1
                             : forced_mbps_ != 0                            ? forced_mbps_
                                                                            : link.rate.mbps();
        if (mbps != link.applied_mbps && dongle_radio::set_peer_rate(link.binding.mac, mbps) == ESP_OK) {
            link.applied_mbps = mbps;
        }
        // Stamped before the call: the radio may report back before it returns.
        const uint32_t sent_at_us = now_us();
        const esp_err_t err = frame_len > 0 ? send_counted(link.binding.mac, frame, frame_len) : ESP_FAIL;
        stalls_.seal.add(sent_at_us - seal_from_us);
        stalls_.send.add(now_us() - sent_at_us);
        if (err != ESP_OK) {
            if (err == ESP_ERR_ESPNOW_NO_MEM) {
                ++link.queue_full;
            }
            link.sender.on_send_result(false, now_ms);
            continue;
        }
        link.sent_at_us = sent_at_us;
        if (slot == selected_) {
            stalls_.on_active_sent(link.sent_at_us);
        } else {
            stalls_.on_other(slot, true);
        }
        if (slot == selected_ && input_pending_) {
            const uint32_t us = link.sent_at_us - input_since_us_;
            input_max_us_ = us > input_max_us_ ? us : input_max_us_;
            input_sum_us_ += us;
            ++input_count_;
            input_pending_ = false;
        }
    }
}

uint32_t ReceiverHub::next_deadline_ms(uint32_t now_ms) const {
    uint32_t wait = 1000;
    for (const Link& link : links_) {
        if (link.bound) {
            const uint32_t d = link.sender.next_deadline_ms(now_ms);
            wait = d < wait ? d : wait;
        }
    }
    return wait;
}

bool ReceiverHub::online(int slot, uint32_t now_ms) const {
    return bound(slot) && links_[slot].sender.online(now_ms);
}

uint32_t ReceiverHub::take_presence_changes(uint32_t now_ms) {
    uint32_t changed = 0;
    for (int slot = 0; slot < kSlotCount; ++slot) {
        Link& link = links_[slot];
        const bool now_online = link.bound && link.sender.online(now_ms);
        if (now_online != link.online_reported) {
            link.online_reported = now_online;
            changed |= 1u << slot;
        }
    }
    return changed;
}

void ReceiverHub::write(JsonWriter& w, uint32_t now_ms) const {
    w.begin_object();
    w.kv_bool("radio", radio_up()).kv("channel", kChannel).kv("epoch", counter_.epoch());
    uint8_t mac[6];
    dongle_radio::station_mac(mac);
    w.key("router_mac").mac(mac);
    w.kv("selected", selected_ + 1).kv("unknown_frames", unknown_frames_);
    w.key("input_to_radio_us").begin_object();
    w.kv("count", input_count_).kv("max", input_max_us_);
    w.kv("mean", input_count_ == 0 ? 0u : static_cast<uint32_t>(input_sum_us_ / input_count_));
    w.end_object();
    w.key("slots").begin_array();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        const Link& link = links_[slot];
        if (!link.bound) {
            continue;
        }
        const dongle::SenderStats& s = link.sender.stats();
        const dongle::StatusMessage& st = link.sender.status();
        w.begin_object().kv("slot", slot + 1).key("mac").mac(link.binding.mac);
        w.kv_bool("online", link.sender.online(now_ms)).kv_bool("selected", link.sender.selected());
        w.kv("rssi", link.rssi);
        if (link.sender.has_status()) {
            w.kv("last_status_ms_ago", now_ms - link.sender.last_status_ms());
            w.kv_bool("usb_mounted", st.usb_mounted).kv_bool("usb_suspended", st.usb_suspended);
            w.kv_bool("dozing", st.dozing);
            if (st.temp_c != dongle::kNoTemperature) {
                w.kv("temp_c", static_cast<int32_t>(st.temp_c));
            }
            w.kv("tx_dbm", st.tx_dbm).kv("mbps", link.applied_mbps);
            w.kv_bool("remote_wakeup", st.remote_wakeup).kv("leds", st.leds);
            w.kv("hold_releases", st.hold_releases);
            char fw[12];
            std::snprintf(fw, sizeof(fw), "%u.%u", st.fw_major, st.fw_minor);
            w.kv("fw", fw);
        }
        w.kv("frames", s.frames).kv("acked", s.acked).kv("lost", s.lost).kv("ack_timeouts", s.ack_timeouts);
        w.kv("motion_dropped", s.motion_dropped).kv("queue_full", link.queue_full);
        w.kv("rx_frames", link.rx_frames).kv("auth_failures", link.auth_failures).kv("replays", link.replays);
        w.kv("stale", link.stale);
        w.kv("ack_mean_us", link.ack_count == 0 ? 0u : static_cast<uint32_t>(link.ack_sum_us / link.ack_count));
        w.kv("ack_max_us", link.ack_max_us);
        w.end_object();
    }
    w.end_array();
    w.end_object();
}

void ReceiverHub::write_stalls(JsonWriter& w, uint32_t now_ms) const {
    using dongle::StallRecorder;
    w.begin_object();
    w.kv("now_ms", now_ms).kv("threshold_us", StallRecorder::kThresholdUs);
    w.kv("count", stalls_.count()).kv("max_us", stalls_.max_us());
    w.key("bucket_edges_us").begin_array();
    for (uint32_t edge : StallRecorder::kEdgesUs) {
        w.num(edge);
    }
    w.end_array();
    w.key("buckets").begin_array();
    for (size_t i = 0; i < StallRecorder::kBuckets; ++i) {
        w.num(stalls_.bucket(i));
    }
    w.end_array();
    w.key("mouse_gap_edges_us").begin_array();
    for (uint32_t edge : StallRecorder::kGapEdgesUs) {
        w.num(edge);
    }
    w.end_array();
    w.key("mouse_gaps").begin_array();
    for (size_t i = 0; i < StallRecorder::kGaps; ++i) {
        w.num(stalls_.gap(i));
    }
    w.end_array();
    const auto timing = [&w](const char* name, const dongle::Timing& t) {
        w.key(name).begin_object().kv("count", t.count).kv("mean", t.mean_us()).kv("max", t.max_us).end_object();
    };
    timing("loop_us", stalls_.loop);
    timing("seal_us", stalls_.seal);
    timing("send_us", stalls_.send);
    timing("radio_us", stalls_.radio);
    w.key("last").begin_array();
    for (size_t i = 0; i < stalls_.size(); ++i) {
        const dongle::Stall& s = stalls_.at(i);
        w.begin_object().kv("at_ms", s.at_ms).kv("us", s.us).kv("loop_us", s.loop_us).kv("radio_us", s.radio_us);
        w.kv("lost", static_cast<uint32_t>(s.lost)).key("other_slots").begin_array();
        for (int slot = 0; slot < kSlotCount; ++slot) {
            if (s.others & (1u << slot)) {
                w.num(static_cast<uint32_t>(slot + 1));
            }
        }
        w.end_array();
        w.end_object();
    }
    w.end_array();
    w.end_object();
}

void ReceiverHub::write_telemetry(JsonWriter& w, uint32_t now_ms, uint32_t since) const {
    using dongle::StallRecorder;
    constexpr uint32_t kMostStalls = 8;
    w.begin_object();
    w.kv("selected", selected_ + 1).kv("late_results", g_late_results.load());
    w.kv("stalls", stalls_.count()).kv("max_us", stalls_.max_us());
    w.key("buckets").begin_array();
    for (size_t i = 0; i < StallRecorder::kBuckets; ++i) {
        w.num(stalls_.bucket(i));
    }
    w.end_array();
    w.key("mouse_gaps").begin_array();
    for (size_t i = 0; i < StallRecorder::kGaps; ++i) {
        w.num(stalls_.gap(i));
    }
    w.end_array();
    const auto timing = [&w](const char* name, const dongle::Timing& t) {
        w.key(name).begin_array().num(t.count).num(t.mean_us()).num(t.max_us).end_array();
    };
    timing("loop_us", stalls_.loop);
    timing("seal_us", stalls_.seal);
    timing("send_us", stalls_.send);
    timing("radio_us", stalls_.radio);
    w.key("new_stalls").begin_array();
    const uint32_t count = stalls_.count();
    const uint32_t fresh = count > since ? count - since : 0;
    const size_t show = fresh < kMostStalls ? fresh : kMostStalls;
    for (size_t i = stalls_.size() - (show < stalls_.size() ? show : stalls_.size()); i < stalls_.size(); ++i) {
        const dongle::Stall& s = stalls_.at(i);
        w.begin_object().kv("at_ms", s.at_ms).kv("us", s.us).kv("loop_us", s.loop_us).kv("radio_us", s.radio_us);
        w.kv("lost", static_cast<uint32_t>(s.lost)).kv("others", static_cast<uint32_t>(s.others)).end_object();
    }
    w.end_array();
    w.key("receivers").begin_array();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        const Link& link = links_[slot];
        if (!link.bound) {
            continue;
        }
        const dongle::SenderStats& s = link.sender.stats();
        const dongle::StatusMessage& st = link.sender.status();
        w.begin_object().kv("slot", slot + 1).kv_bool("online", link.sender.online(now_ms));
        w.kv_bool("dozing", st.dozing).kv("rssi", link.rssi).kv("temp_c", static_cast<int32_t>(st.temp_c));
        w.kv("frames", s.frames).kv("lost", s.lost).kv("timeouts", s.ack_timeouts);
        w.kv("motion_dropped", s.motion_dropped).kv("queue_full", link.queue_full);
        w.kv("mbps", link.applied_mbps).kv("rate_up", link.rate.steps_up()).kv("rate_down", link.rate.steps_down());
        w.kv("hold_releases", st.hold_releases).end_object();
    }
    w.end_array();
    w.end_object();
}

void ReceiverHub::reset_stats() {
    input_count_ = input_max_us_ = 0;
    input_sum_us_ = 0;
    unknown_frames_ = 0;
    for (Link& link : links_) {
        link.ack_max_us = link.ack_count = 0;
        link.ack_sum_us = 0;
    }
}

}  // namespace router
