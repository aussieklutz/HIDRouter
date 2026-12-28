#include "receivers.hpp"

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
    link.sender.set_selected(slot == selected_);
    link.online_reported = false;
    if (ensure_radio() != ESP_OK || !link.cipher.set_key(binding.key)) {
        ESP_LOGE(kTag, "slot %d: receiver link not started", slot + 1);
        return;
    }
    dongle_radio::add_peer(binding.mac);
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
            dongle_radio::send(link.binding.mac, frame, frame_len);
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
    if ((out.keyboard_changed || out.consumer_changed || out.mouse_changed) && !input_pending_) {
        input_pending_ = true;
        input_since_us_ = t_us;
    }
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
        result.status = true;
        result.leds = status.leds;
        result.leds_changed = !had || before != status.leds;
    }
    return result;
}

void ReceiverHub::on_radio_sent(const RadioData& data, uint32_t now_ms) {
    const int slot = slot_of(data.mac);
    if (slot < 0) {
        return;
    }
    Link& link = links_[slot];
    if (link.sender.in_flight() && data.delivered) {
        const uint32_t us = now_us() - link.sent_at_us;
        link.ack_max_us = us > link.ack_max_us ? us : link.ack_max_us;
        link.ack_sum_us += us;
        ++link.ack_count;
    }
    if (data.delivered) {
        link.last_acked_ms = now_ms;
    }
    link.sender.on_send_result(data.delivered, now_ms);
}

void ReceiverHub::pump(uint32_t now_ms) {
    if (!radio_up()) {
        return;
    }
    // A dozing receiver hears only in short wake windows, so reaching it takes
    // a burst of retries. While the active receiver is in use those bursts
    // would sit in the radio's queue ahead of its input and make it stutter:
    // hold back heartbeats (not real content) to dozing receivers until it is
    // quiet, but never for longer than kDozeHeartbeatMaxGapMs.
    constexpr uint32_t kActiveQuietMs = 300;
    constexpr uint32_t kDozeHeartbeatMaxGapMs = 8000;
    const bool active_busy = selected_ >= 0 && links_[selected_].bound &&
                             (links_[selected_].sender.in_flight() ||
                              static_cast<int32_t>(now_ms - (active_frame_ms_ + kActiveQuietMs)) < 0);
    for (int slot = 0; slot < kSlotCount; ++slot) {
        Link& link = links_[slot];
        if (!link.bound) {
            continue;
        }
        link.sender.set_identity(static_cast<uint8_t>(slot + 1), slots::color_index(slot));
        const uint8_t level = link.binding.tx_level < dongle::kTxLevelCount ? link.binding.tx_level
                                                                           : dongle::kTxLevelDefault;
        link.sender.set_tx_dbm(dongle::kTxLevelDbm[level]);
        if (slot != selected_ && active_busy && link.sender.peer_dozing() && !link.sender.urgent() &&
            static_cast<int32_t>(now_ms - (link.last_acked_ms + kDozeHeartbeatMaxGapMs)) < 0) {
            ++link.deferred;
            continue;
        }
        dongle::StateMessage state;
        if (!link.sender.poll(now_ms, &state)) {
            continue;
        }
        uint8_t msg[dongle::kMaxMessage];
        const size_t len = dongle::encode_state(state, msg, sizeof(msg));
        uint8_t frame[dongle::kMaxFrame];
        const size_t frame_len =
            link.cipher.seal(counter_.next(dongle::Direction::kToReceiver), msg, len, frame, sizeof(frame));
        const esp_err_t err = frame_len > 0 ? dongle_radio::send(link.binding.mac, frame, frame_len) : ESP_FAIL;
        if (err != ESP_OK) {
            if (err == ESP_ERR_ESPNOW_NO_MEM) {
                ++link.queue_full;
            }
            link.sender.on_send_result(false, now_ms);
            continue;
        }
        link.sent_at_us = now_us();
        if (slot == selected_) {
            active_frame_ms_ = now_ms;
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
            w.kv("tx_dbm", st.tx_dbm);
            w.kv_bool("remote_wakeup", st.remote_wakeup).kv("leds", st.leds);
            w.kv("hold_releases", st.hold_releases);
            char fw[12];
            std::snprintf(fw, sizeof(fw), "%u.%u", st.fw_major, st.fw_minor);
            w.kv("fw", fw);
        }
        w.kv("frames", s.frames).kv("acked", s.acked).kv("lost", s.lost).kv("ack_timeouts", s.ack_timeouts);
        w.kv("motion_dropped", s.motion_dropped).kv("queue_full", link.queue_full).kv("deferred", link.deferred);
        w.kv("rx_frames", link.rx_frames).kv("auth_failures", link.auth_failures).kv("replays", link.replays);
        w.kv("stale", link.stale);
        w.kv("ack_mean_us", link.ack_count == 0 ? 0u : static_cast<uint32_t>(link.ack_sum_us / link.ack_count));
        w.kv("ack_max_us", link.ack_max_us);
        w.end_object();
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
