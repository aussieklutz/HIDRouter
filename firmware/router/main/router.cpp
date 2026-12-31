#include "router.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "ble_hid.hpp"
#include "console.hpp"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "indicator.hpp"
#include "json_writer.hpp"
#include "receivers.hpp"
#include "router_core/ble_report_map.hpp"
#include "router_core/input_pipeline.hpp"
#include "router_core/link_controller.hpp"
#include "router_core/slot_palette.hpp"
#include "router_core/report_scheduler.hpp"
#include "slot_store.hpp"
#include "usb_input.hpp"

namespace router {

namespace {

constexpr const char* kTag = "router";
// Release builds pass -DHIDRTR_FW_VERSION=\"x.y.z\" (.github/workflows/release.yml).
#ifndef HIDRTR_FW_VERSION
#define HIDRTR_FW_VERSION "3.0.0-dev"
#endif
constexpr const char* kFirmwareVersion = HIDRTR_FW_VERSION;
constexpr size_t kQueueDepth = 48;
constexpr size_t kEventRing = 96;
constexpr size_t kEventSize = 176;
constexpr size_t kHistoryDepth = 64;
constexpr uint32_t kLatencyEdgesUs[] = {2000, 5000, 10000, 20000, 50000, 100000, 250000};
constexpr size_t kLatencyBuckets = sizeof(kLatencyEdgesUs) / sizeof(kLatencyEdgesUs[0]) + 1;

QueueHandle_t g_queue = nullptr;
std::atomic<uint32_t> g_queue_drops{0};

uint32_t now_ms() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

uint32_t now_us() {
    return static_cast<uint32_t>(esp_timer_get_time());
}

int hci_code(int32_t status) {
    return status >= BLE_HS_ERR_HCI_BASE && status < BLE_HS_ERR_HCI_BASE + 0x100 ? status - BLE_HS_ERR_HCI_BASE : -1;
}

const char* kind_name(ReportKind kind) {
    switch (kind) {
        case ReportKind::kKeyboard:
            return "keyboard";
        case ReportKind::kMouse:
            return "mouse";
        case ReportKind::kConsumer:
            return "consumer";
    }
    return "?";
}

struct LatencyStats {
    uint32_t count = 0;
    uint64_t sum_us = 0;
    uint32_t max_us = 0;
    uint32_t buckets[kLatencyBuckets] = {};

    void add(uint32_t us) {
        ++count;
        sum_us += us;
        max_us = us > max_us ? us : max_us;
        size_t i = 0;
        while (i < kLatencyBuckets - 1 && us >= kLatencyEdgesUs[i]) {
            ++i;
        }
        ++buckets[i];
    }
};

struct HistoryEntry {
    ReportKind kind = ReportKind::kKeyboard;
    uint32_t ingress_us = 0;
    uint32_t sent_us = 0;
    uint8_t modifiers = 0;
    uint8_t keys[kMaxKeys] = {};
    uint8_t buttons = 0;
    int16_t x = 0;
    int16_t y = 0;
    int8_t wheel = 0;
    uint16_t consumer = 0;
};

struct Connection {
    bool up = false;
    uint16_t handle = 0;
    uint8_t peer_type = 0;
    uint8_t peer[6] = {};
    uint16_t interval = 0;
    uint16_t latency = 0;
    uint16_t timeout = 0;
    uint16_t mtu = 23;
    bool encrypted = false;
    bool authenticated = false;
    bool bonded = false;
    uint8_t key_size = 0;
    bool params_fallback_tried = false;
};

enum class PairIo : uint8_t { kAuto, kKeyboard, kNone };

// A receiver plugged into the USB port, waiting for its key to be confirmed.
struct PendingBind {
    bool active = false;
    int slot = -1;
    int stale_slot = -1;  // the slot this receiver was bound to before, if any
    slots::ReceiverBinding binding;
};

bool parse_mac(const char* text, uint8_t out[6]) {
    unsigned v[6];
    if (std::sscanf(text, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        if (v[i] > 0xFF) {
            return false;
        }
        out[i] = static_cast<uint8_t>(v[i]);
    }
    return true;
}

class Router {
public:
    void run();
    void handle(const RouterMsg& msg);

private:
    // Events.
    class Event {
    public:
        Event(Router& r, const char* name) : router_(r), w_(buf_, sizeof(buf_)) {
            w_.begin_object();
            w_.kv("evt", name);
            w_.kv("seq", r.event_seq_);
            w_.kv("t", now_ms());
        }
        JsonWriter& w() { return w_; }
        ~Event() {
            w_.end_object();
            router_.store_event(buf_);
        }

    private:
        Router& router_;
        char buf_[kEventSize];
        JsonWriter w_;
    };
    void store_event(const char* json);

    // Dispatch.
    void handle_ble(const BleEventData& e);
    void handle_usb_input(uint8_t source, const DecodedInput& input, uint32_t t_us);
    void handle_button(ButtonGesture gesture);
    void apply_output(const PipelineOutput& out, uint32_t t_us);
    void execute(const LinkAction& action);
    void drain_actions();
    void pump();
    void send_now(const OutgoingReport& report);
    void update_indicator();
    bool forwarding() const;

    // Receivers.
    void sync_receivers();
    void handle_radio_rx(const RadioData& data);
    void handle_receiver_attached(const ReceiverUsbData& r);
    void handle_receiver_bound(const ReceiverUsbData& r);
    bool new_binding(int slot, const uint8_t mac[6], slots::ReceiverBinding* binding, dongle::BindRequest* request);
    void finish_binding(int slot, const slots::ReceiverBinding& binding);

    // Commands.
    void handle_command(char* line);
    void reply_ok(uint32_t id, const char* result_json);
    void reply_error(uint32_t id, const char* error);
    void write_reply(const char* line);
    void swap_slots(int a, int b);
    uint8_t command_origin_ = kOriginUart;
    void write_state(JsonWriter& w);
    void write_stats(JsonWriter& w);
    void inject(uint32_t id, int argc, char** argv, const char* rest);
    void inject_state(const KeyboardState& keyboard);
    void inject_tap(uint8_t modifiers, uint8_t key);

    int keyboards_attached() const;

    LinkController link_;
    InputPipeline pipeline_;
    ReportScheduler scheduler_;
    ReceiverHub receivers_;
    PendingBind pending_bind_;
    Connection conn_;
    slots::Config config_;
    // The slot that was active before the current one: hotkey "previous".
    int committed_slot_ = 0;
    int previous_slot_ = -1;
    void pair_or_clear(const char* via);
    PairIo pair_io_ = PairIo::kAuto;
    bool usb_sources_[InputPipeline::kMaxSources] = {};
    bool usb_keyboards_[InputPipeline::kMaxSources] = {};
    uint8_t led_cache_[kSlotCount] = {};
    uint32_t adv_retry_at_ms_ = 0;
    bool adv_retry_pending_ = false;
    bool long_armed_ = false;

    // Evidence.
    uint32_t event_seq_ = 1;
    char events_[kEventRing][kEventSize] = {};
    uint32_t event_seqs_[kEventRing] = {};
    HistoryEntry history_[kHistoryDepth] = {};
    uint32_t history_count_ = 0;
    LatencyStats latency_[3];
    uint32_t usb_inputs_ = 0;
    uint32_t usb_transfer_errors_ = 0;
    uint32_t notifies_ = 0;
    uint32_t notify_no_buffers_ = 0;
    uint32_t notify_errors_ = 0;
    uint32_t not_subscribed_ = 0;
    uint32_t inputs_while_unlinked_ = 0;
};

Router* g_router = nullptr;

// ---- events -----------------------------------------------------------------

void Router::store_event(const char* json) {
    const size_t index = event_seq_ % kEventRing;
    std::snprintf(events_[index], kEventSize, "%s", json);
    event_seqs_[index] = event_seq_;
    ++event_seq_;
    char line[kEventSize + 2];
    std::snprintf(line, sizeof(line), "@%s", json);
    console::write_line(line);
    ble::serial_write_line(line);  // a no-op unless the management tool is subscribed
}

// ---- main loop ---------------------------------------------------------------

void Router::run() {
    config_ = slots::load_config();
    pipeline_.set_extra_button_mode(config_.extra_buttons == 1 ? ExtraButtonMode::kMouse : ExtraButtonMode::kConsumer);
    pipeline_.set_hotkeys(config_.hotkeys);
    LinkTiming timing;
    timing.settle_ms = config_.settle_ms;
    timing.cooldown_ms = config_.cooldown_ms;
    link_.set_timing(timing);

    const int active = slots::load_active_slot();
    slots::set_active(active);
    committed_slot_ = active;
    link_.restore(active, slots::paired_flags(), slots::receiver_flags());
    const esp_err_t radio_err = receivers_.begin();
    {
        Event e(*this, "boot");
        e.w().kv("fw", kFirmwareVersion).kv("active_slot", active + 1);
        e.w().kv("reset_reason", static_cast<int>(esp_reset_reason()));
        e.w().kv_bool("radio", receivers_.radio_up()).kv_bool("radio_ok", radio_err == ESP_OK);
    }
    update_indicator();

    RouterMsg msg;
    for (;;) {
        const uint32_t now = now_ms();
        uint32_t wait = link_.next_deadline_ms(now);
        const uint32_t receiver_wait = receivers_.next_deadline_ms(now);
        wait = receiver_wait < wait ? receiver_wait : wait;
        if (scheduler_.pending()) {
            wait = wait > 2 ? 2 : wait;
        }
        const uint32_t pipeline_wait = pipeline_.next_deadline_ms(now);
        wait = pipeline_wait < wait ? pipeline_wait : wait;
        if (adv_retry_pending_) {
            const int32_t delta = static_cast<int32_t>(adv_retry_at_ms_ - now);
            wait = delta <= 0 ? 0 : (static_cast<uint32_t>(delta) < wait ? static_cast<uint32_t>(delta) : wait);
        }
        if (xQueueReceive(g_queue, &msg, pdMS_TO_TICKS(wait == 0 ? 0 : wait)) == pdTRUE) {
            handle(msg);
            for (int i = 0; i < 32 && xQueueReceive(g_queue, &msg, 0) == pdTRUE; ++i) {
                handle(msg);
            }
        }
        if (adv_retry_pending_ && static_cast<int32_t>(now_ms() - adv_retry_at_ms_) >= 0) {
            adv_retry_pending_ = false;
            link_.on_advertising_stopped(now_ms());
        }
        {
            PipelineOutput out;
            pipeline_.tick(now_ms(), &out);
            if (out.control.action != ControlAction::kNone || out.keyboard_changed) {
                apply_output(out, now_us());
            }
        }
        link_.tick(now_ms());
        drain_actions();
        pump();
        sync_receivers();
        update_indicator();
    }
}

void Router::handle(const RouterMsg& msg) {
    switch (msg.type) {
        case MsgType::kUsbInput:
            ++usb_inputs_;
            handle_usb_input(msg.source, msg.input, msg.t_us);
            break;
        case MsgType::kUsbAttached: {
            if (msg.source < InputPipeline::kMaxSources) {
                usb_sources_[msg.source] = true;
                usb_keyboards_[msg.source] = msg.usb.keyboard;
            }
            Event e(*this, "usb_attached");
            e.w().kv("source", msg.usb.source).kv("addr", msg.usb.device_address).kv("iface", msg.usb.interface);
            e.w().kv("vid", msg.usb.vid).kv("pid", msg.usb.pid);
            e.w().kv_bool("keyboard", msg.usb.keyboard).kv_bool("mouse", msg.usb.mouse);
            e.w().kv_bool("consumer", msg.usb.consumer).kv_bool("led", msg.usb.led_output);
            e.w().kv_bool("boot", msg.usb.boot_protocol);
            break;
        }
        case MsgType::kUsbDetached: {
            if (msg.source < InputPipeline::kMaxSources) {
                usb_sources_[msg.source] = false;
                usb_keyboards_[msg.source] = false;
            }
            PipelineOutput out;
            pipeline_.on_source_removed(msg.source, &out);
            apply_output(out, msg.t_us);
            Event e(*this, "usb_detached");
            e.w().kv("source", msg.source);
            break;
        }
        case MsgType::kUsbError:
            ++usb_transfer_errors_;
            break;
        case MsgType::kBle:
            handle_ble(msg.ble);
            break;
        case MsgType::kButton:
            handle_button(msg.button);
            break;
        case MsgType::kRadioRx:
            handle_radio_rx(msg.radio);
            break;
        case MsgType::kRadioSent:
            receivers_.on_radio_sent(msg.radio, now_ms(), msg.t_us);
            receivers_.pump(now_ms());
            break;
        case MsgType::kReceiverAttached:
            handle_receiver_attached(msg.receiver);
            break;
        case MsgType::kReceiverBindResult:
            handle_receiver_bound(msg.receiver);
            break;
        case MsgType::kCommand: {
            char line[sizeof(msg.text)];
            std::memcpy(line, msg.text, sizeof(line));
            line[sizeof(line) - 1] = '\0';
            command_origin_ = msg.source;
            handle_command(line);
            command_origin_ = kOriginUart;
            break;
        }
    }
    drain_actions();
}

int Router::keyboards_attached() const {
    int n = 0;
    for (bool k : usb_keyboards_) {
        n += k ? 1 : 0;
    }
    return n;
}

bool Router::forwarding() const {
    return conn_.up && conn_.encrypted && !pipeline_.passkey_capture();
}

// ---- input -------------------------------------------------------------------

void Router::handle_usb_input(uint8_t source, const DecodedInput& input, uint32_t t_us) {
    PipelineOutput out;
    pipeline_.on_input(source, input, now_ms(), &out);
    apply_output(out, t_us);
}

void Router::apply_output(const PipelineOutput& out, uint32_t t_us) {
    const uint32_t now = now_ms();
    if (out.control.action == ControlAction::kNextSlot) {
        link_.request_next(true, now);
        Event e(*this, "control");
        e.w().kv("action", "next").kv("target", link_.snapshot(now).ui_slot + 1);
    } else if (out.control.action == ControlAction::kSelectSlot) {
        link_.request_select(out.control.slot, false, now);
        Event e(*this, "control");
        e.w().kv("action", "select").kv("target", out.control.slot + 1);
    } else if (out.control.action == ControlAction::kPreviousSlot) {
        // Back and forth between the last two slots; with no history yet, next.
        const int target = previous_slot_ >= 0 && previous_slot_ != committed_slot_ ? previous_slot_ : -1;
        if (target >= 0) {
            link_.request_select(target, false, now);
        } else {
            link_.request_next(true, now);
        }
        Event e(*this, "control");
        e.w().kv("action", "previous").kv("target", target >= 0 ? target + 1 : link_.snapshot(now).ui_slot + 1);
    } else if (out.control.action == ControlAction::kPairOrClear) {
        pair_or_clear("hotkey");
    } else if (out.control.action == ControlAction::kHotkeysOff) {
        Event e(*this, "hotkeys");
        e.w().kv_bool("enabled", false).kv("seconds", InputPipeline::kBypassMs / 1000);
    } else if (out.control.action == ControlAction::kHotkeysOn) {
        Event e(*this, "hotkeys");
        e.w().kv_bool("enabled", true);
    }

    switch (out.passkey.action) {
        case PasskeyAction::kEdited: {
            Event e(*this, "passkey_typing");
            e.w().kv("digits", out.passkey.digits);
            break;
        }
        case PasskeyAction::kSubmit: {
            const esp_err_t err = conn_.up ? ble::inject_passkey(conn_.handle, out.passkey.value) : ESP_FAIL;
            Event e(*this, "passkey_submitted");
            e.w().kv("source", "keyboard").kv_bool("ok", err == ESP_OK);
            break;
        }
        case PasskeyAction::kCancel: {
            link_.request_cancel_pairing(now);
            Event e(*this, "pairing_cancelled");
            e.w().kv("by", "escape");
            break;
        }
        case PasskeyAction::kNone:
            break;
    }

    if (link_.snapshot(now).active_receiver) {
        receivers_.note_activity(now);
        receivers_.apply(out, t_us);
        receivers_.pump(now);
        return;
    }
    if (!forwarding()) {
        if (out.keyboard_changed || out.mouse_changed || out.consumer_changed) {
            ++inputs_while_unlinked_;
        }
        return;
    }
    if (out.keyboard_changed) {
        scheduler_.push_keyboard(out.keyboard, t_us);
    }
    if (out.consumer_changed) {
        scheduler_.push_consumer(out.consumer, t_us);
    }
    if (out.mouse_changed) {
        scheduler_.push_mouse(out.mouse, t_us);
    }
}

// The button's long press, also a hotkey action: pair an empty slot, clear an
// occupied one (a receiver slot is unbound).
void Router::pair_or_clear(const char* via) {
    const uint32_t now = now_ms();
    const LinkSnapshot snap = link_.snapshot(now);
    const int slot = snap.ui_slot;
    if (slot != snap.active_slot) {
        link_.request_select(slot, false, now);
    }
    const bool occupied = link_.slot_occupied(slot);
    if (occupied) {
        link_.request_clear(slot, now);
    } else {
        link_.request_pair(now);
    }
    Event e(*this, std::strcmp(via, "button") == 0 ? "button" : "control");
    if (std::strcmp(via, "button") == 0) {
        e.w().kv("gesture", "long");
    }
    e.w().kv("action", occupied ? "clear" : "pair").kv("slot", slot + 1);
}

void Router::handle_button(ButtonGesture gesture) {
    const uint32_t now = now_ms();
    switch (gesture) {
        case ButtonGesture::kShort: {
            link_.request_next(true, now);
            Event e(*this, "button");
            e.w().kv("gesture", "short").kv("target", link_.snapshot(now).ui_slot + 1);
            break;
        }
        case ButtonGesture::kLongArmed: {
            long_armed_ = true;
            Event e(*this, "button");
            e.w().kv("gesture", "long_armed");
            break;
        }
        case ButtonGesture::kLong:
            long_armed_ = false;
            pair_or_clear("button");
            break;
    }
}

// ---- BLE -----------------------------------------------------------------------

void Router::handle_ble(const BleEventData& e) {
    const uint32_t now = now_ms();
    switch (e.type) {
        case BleEvent::kStackReady: {
            link_.on_stack_ready(now);
            Event ev(*this, "ble_ready");
            break;
        }
        case BleEvent::kStackReset: {
            conn_ = Connection{};
            link_.on_stack_reset(now);
            Event ev(*this, "ble_reset");
            ev.w().kv("reason", e.status);
            break;
        }
        case BleEvent::kAdvertisingStopped:
            link_.on_advertising_stopped(now);
            break;
        case BleEvent::kConnected: {
            conn_ = Connection{};
            conn_.up = true;
            conn_.handle = e.conn_handle;
            conn_.peer_type = e.peer_type;
            std::memcpy(conn_.peer, e.peer, 6);
            conn_.interval = e.interval;
            conn_.latency = e.latency;
            conn_.timeout = e.timeout;
            scheduler_.reset(now_us());
            scheduler_.set_interval_us(static_cast<uint32_t>(e.interval) * 1250);
            link_.on_connected(e.conn_handle, now);
            const LinkSnapshot snap = link_.snapshot(now);
            Event ev(*this, "connected");
            ev.w().kv("slot", snap.conn_slot + 1).kv("handle", e.conn_handle);
            ev.w().key("peer").address(e.peer);
            ev.w().kv("peer_type", e.peer_type).kv_bool("pairing", snap.conn_pairing_session);
            ev.w().kv("interval_us", static_cast<uint32_t>(e.interval) * 1250);
            break;
        }
        case BleEvent::kDisconnected: {
            const LinkSnapshot before = link_.snapshot(now);
            const bool was_ours = conn_.up && conn_.handle == e.conn_handle;
            if (was_ours) {
                conn_ = Connection{};
            }
            ble::clear_subscriptions();
            scheduler_.reset(now_us());
            link_.on_disconnected(e.conn_handle, now);
            Event ev(*this, "disconnected");
            ev.w().kv("slot", before.conn_slot + 1).kv("reason", e.status).kv("hci", hci_code(e.status));
            ev.w().kv("drop", drop_reason_name(before.last_drop));
            break;
        }
        case BleEvent::kEncryptionChanged: {
            const bool ok = e.status == 0 && e.flag_a;
            if (conn_.up && conn_.handle == e.conn_handle) {
                conn_.encrypted = ok;
                conn_.authenticated = e.flag_b;
                conn_.bonded = e.flag_c;
                conn_.key_size = e.key_size;
            }
            const int slot = link_.snapshot(now).conn_slot;
            if (ok && slot >= 0) {
                const slots::SlotInfo info = slots::info(slot);
                if (info.paired && info.gatt_version != ble_hid::kGattLayoutVersion) {
                    // The host cached a different attribute layout: tell it to rediscover.
                    ble::indicate_service_changed();
                    slots::set_gatt_version(slot, ble_hid::kGattLayoutVersion);
                    Event ev(*this, "service_changed");
                    ev.w().kv("slot", slot + 1).kv("from", info.gatt_version);
                }
            }
            link_.on_encryption(e.conn_handle, ok, now);
            {
                Event ev(*this, "encryption");
                ev.w().kv("slot", slot + 1).kv_bool("ok", ok).kv("status", e.status).kv("hci", hci_code(e.status));
                ev.w().kv_bool("authenticated", e.flag_b).kv_bool("bonded", e.flag_c).kv("key_size", e.key_size);
            }
            if (!ok && e.status != 0) {
                const int hci = hci_code(e.status);
                if (hci == 0x06 || hci == 0x3D || hci == 0x05) {
                    indicator::flash_error();
                    Event ev(*this, "host_bond_mismatch");
                    ev.w().kv("slot", slot + 1).kv("hci", hci);
                    ev.w().kv("hint", "clear the slot and pair again; remove the old entry on the host");
                }
            }
            break;
        }
        case BleEvent::kPasskeyRequested: {
            link_.on_passkey_requested(e.conn_handle, now);
            Event ev(*this, "passkey_requested");
            ev.w().kv("slot", link_.snapshot(now).conn_slot + 1).kv("handle", e.conn_handle);
            break;
        }
        case BleEvent::kPasskeyDisplayed: {
            Event ev(*this, "passkey_display");
            ev.w().kv("passkey", e.value);
            break;
        }
        case BleEvent::kNumericComparison: {
            Event ev(*this, "numeric_comparison_rejected");
            ev.w().kv("value", e.value);
            break;
        }
        case BleEvent::kPairingComplete: {
            const int slot = link_.snapshot(now).conn_slot;
            const bool bonded = slot >= 0 && slots::info(slot).paired;
            if (e.status != 0) {
                link_.on_pairing_failed(e.conn_handle, now);
                indicator::flash_error();
                Event ev(*this, "pairing_failed");
                ev.w().kv("slot", slot + 1).kv("status", e.status).kv("reason", "smp_error");
            } else {
                // NimBLE reports completion before it writes the keys, so the bond
                // may not be stored yet: bond_stored (or bond_rejected) settles it.
                Event ev(*this, "pairing_complete");
                ev.w().kv("slot", slot + 1).kv_bool("authenticated", conn_.authenticated);
                ev.w().kv_bool("bond_stored", bonded);
            }
            break;
        }
        case BleEvent::kBondStored: {
            slots::set_gatt_version(e.slot, ble_hid::kGattLayoutVersion);
            link_.on_bond_stored(e.slot, now);
            const slots::SlotInfo info = slots::info(e.slot);
            Event ev(*this, "bond_stored");
            ev.w().kv("slot", e.slot + 1).key("peer").address(info.peer);
            ev.w().kv_bool("authenticated", info.authenticated).kv_bool("sc", info.secure_connections);
            break;
        }
        case BleEvent::kBondDeleted: {
            link_.set_slot_paired(e.slot, false);
            Event ev(*this, "bond_deleted");
            ev.w().kv("slot", e.slot + 1);
            break;
        }
        case BleEvent::kBondRejected: {
            if (conn_.up) {
                link_.on_pairing_failed(conn_.handle, now);  // the keys were not kept: drop the link
            }
            indicator::flash_error();
            Event ev(*this, "bond_rejected");
            ev.w().kv("slot", e.slot + 1).kv("hint", "slot is occupied or not in pairing mode");
            break;
        }
        case BleEvent::kRepeatPairing: {
            Event ev(*this, "repeat_pairing");
            ev.w().kv_bool("allowed", e.flag_a);
            break;
        }
        case BleEvent::kSubscribe: {
            Event ev(*this, "subscribe");
            ev.w().kv("attr", e.value).kv_bool("notify", e.flag_a).kv("reason", e.status);
            break;
        }
        case BleEvent::kConnParamsUpdated: {
            if (conn_.up && conn_.handle == e.conn_handle && e.status == 0) {
                conn_.interval = e.interval;
                conn_.latency = e.latency;
                conn_.timeout = e.timeout;
                scheduler_.set_interval_us(static_cast<uint32_t>(e.interval) * 1250);
            } else if (conn_.up && e.status != 0 && !conn_.params_fallback_tried) {
                conn_.params_fallback_tried = true;
                ble::request_conn_params(conn_.handle, true);
            }
            Event ev(*this, "conn_params");
            ev.w().kv("status", e.status).kv("interval_us", static_cast<uint32_t>(conn_.interval) * 1250);
            ev.w().kv("latency", conn_.latency).kv("timeout_ms", static_cast<uint32_t>(conn_.timeout) * 10);
            break;
        }
        case BleEvent::kLedOutput: {
            const int slot = link_.snapshot(now).conn_slot;
            if (slot >= 0) {
                led_cache_[slot] = static_cast<uint8_t>(e.value);
            }
            usb::set_leds(static_cast<uint8_t>(e.value));
            Event ev(*this, "led_output");
            ev.w().kv("slot", slot + 1).kv("leds", e.value);
            break;
        }
        case BleEvent::kProtocolMode: {
            scheduler_.set_mouse_limit(e.value == 0 ? 127 : 32767);
            Event ev(*this, "protocol_mode");
            ev.w().kv("mode", e.value == 0 ? "boot" : "report");
            break;
        }
        case BleEvent::kMtu:
            conn_.mtu = static_cast<uint16_t>(e.value);
            break;
    }
}

// ---- link actions -----------------------------------------------------------

void Router::drain_actions() {
    LinkAction action;
    while (link_.poll_action(&action)) {
        execute(action);
    }
}

void Router::send_now(const OutgoingReport& report) {
    if (ble::send(conn_.handle, report) == ble::SendResult::kSent) {
        ++notifies_;
    }
}

void Router::execute(const LinkAction& a) {
    const uint32_t now = now_ms();
    switch (a.type) {
        case LinkActionType::kApplyIdentity: {
            slots::set_active(a.slot);
            const slots::SlotInfo info = slots::info(a.slot);
            const esp_err_t err = ble::apply_identity(info.address, slots::name(a.slot));
            usb::set_leds(led_cache_[a.slot]);
            Event e(*this, "identity");
            e.w().kv("slot", a.slot + 1).kv("name", slots::name(a.slot)).key("address").address(info.address);
            e.w().kv_bool("ok", err == ESP_OK);
            break;
        }
        case LinkActionType::kStartAdvertising: {
            bool keyboard_io = false;
            if (a.pairing) {
                keyboard_io = pair_io_ == PairIo::kKeyboard || (pair_io_ == PairIo::kAuto && keyboards_attached() > 0);
                ble::configure_pairing(keyboard_io);
            }
            const esp_err_t err = ble::start_advertising(a.pairing, a.fast);
            Event e(*this, "advertising");
            e.w().kv("slot", a.slot + 1).kv_bool("pairing", a.pairing).kv_bool("fast", a.fast);
            if (a.pairing) {
                e.w().kv("io", keyboard_io ? "keyboard" : "none");
            }
            e.w().kv_bool("ok", err == ESP_OK);
            if (err != ESP_OK) {
                adv_retry_pending_ = true;
                adv_retry_at_ms_ = now + 500;
            }
            break;
        }
        case LinkActionType::kStopAdvertising:
            ble::stop_advertising();
            break;
        case LinkActionType::kReleaseInputs: {
            PipelineOutput ignored;
            pipeline_.mask_held_inputs(&ignored);
            scheduler_.reset(now_us());
            if (conn_.up && conn_.encrypted) {
                OutgoingReport r;
                r.kind = ReportKind::kKeyboard;
                send_now(r);
                r.kind = ReportKind::kMouse;
                send_now(r);
                r.kind = ReportKind::kConsumer;
                send_now(r);
            }
            Event e(*this, "releasing");
            e.w().kv("slot", a.slot + 1).kv("reason", drop_reason_name(link_.snapshot(now).last_drop));
            break;
        }
        case LinkActionType::kTerminate:
            ble::terminate(a.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            break;
        case LinkActionType::kClearSlot: {
            receivers_.unbind(a.slot);
            if (pending_bind_.active && pending_bind_.slot == a.slot) {
                pending_bind_.active = false;  // the result will be ignored
            }
            slots::clear(a.slot);
            led_cache_[a.slot] = 0;
            const slots::SlotInfo info = slots::info(a.slot);
            Event e(*this, "slot_cleared");
            e.w().kv("slot", a.slot + 1).key("new_address").address(info.address).kv("generation", info.generation);
            break;
        }
        case LinkActionType::kMaskInputs: {
            PipelineOutput ignored;
            pipeline_.mask_held_inputs(&ignored);
            scheduler_.reset(now_us());
            break;
        }
        case LinkActionType::kPersistActiveSlot: {
            slots::save_active_slot(a.slot);
            if (a.slot != committed_slot_) {
                previous_slot_ = committed_slot_;
                committed_slot_ = a.slot;
            }
            Event e(*this, "slot_selected");
            e.w().kv("slot", a.slot + 1).kv_bool("paired", link_.slot_paired(a.slot));
            e.w().kv_bool("receiver", link_.slot_receiver(a.slot));
            break;
        }
        case LinkActionType::kPairingWindow: {
            slots::set_pairing_window(a.slot);
            Event e(*this, a.slot >= 0 ? "pairing_window_open" : "pairing_window_closed");
            if (a.slot >= 0) {
                e.w().kv("slot", a.slot + 1).kv("seconds", link_.timing().pairing_window_ms / 1000);
            }
            break;
        }
        case LinkActionType::kPasskeyCapture: {
            pipeline_.set_passkey_capture(a.enabled);
            Event e(*this, "passkey_capture");
            e.w().kv_bool("enabled", a.enabled);
            break;
        }
        case LinkActionType::kRequestConnParams:
            if (conn_.up) {
                ble::request_conn_params(conn_.handle, false);
            }
            break;
    }
}

void Router::pump() {
    if (!forwarding()) {
        return;
    }
    OutgoingReport report;
    const uint32_t t = now_us();
    while (scheduler_.pop(t, &report)) {
        const ble::SendResult result = ble::send(conn_.handle, report);
        if (result == ble::SendResult::kNoBuffers) {
            scheduler_.unpop(report);
            ++notify_no_buffers_;
            return;
        }
        if (result == ble::SendResult::kNotSubscribed) {
            ++not_subscribed_;
            continue;
        }
        if (result == ble::SendResult::kError) {
            ++notify_errors_;
            continue;
        }
        ++notifies_;
        const uint32_t sent = now_us();
        latency_[static_cast<int>(report.kind)].add(sent - report.ingress_us);
        HistoryEntry& h = history_[history_count_ % kHistoryDepth];
        ++history_count_;
        h = HistoryEntry{};
        h.kind = report.kind;
        h.ingress_us = report.ingress_us;
        h.sent_us = sent;
        h.modifiers = report.keyboard.modifiers;
        std::memcpy(h.keys, report.keyboard.keys.data(), kMaxKeys);
        h.buttons = report.mouse.buttons;
        h.x = static_cast<int16_t>(report.mouse.x);
        h.y = static_cast<int16_t>(report.mouse.y);
        h.wheel = static_cast<int8_t>(report.mouse.wheel);
        h.consumer = report.consumer;
    }
}

void Router::update_indicator() {
    const LinkSnapshot s = link_.snapshot(now_ms());
    indicator::View view;
    view.slot = s.ui_slot;
    if (s.phase == LinkPhase::kStackDown) {
        view.mode = indicator::Mode::kOff;
    } else if (pipeline_.passkey_capture()) {
        view.mode = indicator::Mode::kPasskey;
    } else if (s.ui_slot != s.active_slot || s.phase == LinkPhase::kReleasing ||
               s.phase == LinkPhase::kDisconnecting || s.phase == LinkPhase::kCooldown) {
        view.mode = indicator::Mode::kSwitching;
    } else if (s.active_receiver) {
        view.mode = receivers_.online(s.active_slot, now_ms()) ? indicator::Mode::kConnected
                                                               : indicator::Mode::kAdvertising;
    } else if (s.phase == LinkPhase::kConnected) {
        view.mode = s.conn_encrypted ? indicator::Mode::kConnected
                    : s.conn_pairing_session ? indicator::Mode::kPairing
                                             : indicator::Mode::kAdvertising;
    } else if (s.phase == LinkPhase::kAdvertising) {
        view.mode = s.adv_pairing ? indicator::Mode::kPairing : indicator::Mode::kAdvertising;
    } else {
        view.mode = link_.slot_occupied(s.active_slot) ? indicator::Mode::kAdvertising : indicator::Mode::kIdleUnpaired;
    }
    indicator::set_view(view);
}

// ---- receivers -------------------------------------------------------------------

void Router::sync_receivers() {
    const uint32_t now = now_ms();
    const LinkSnapshot s = link_.snapshot(now);
    const int want = s.active_receiver ? s.active_slot : -1;
    if (want != receivers_.selected()) {
        receivers_.select(want);
        if (want >= 0) {
            usb::set_leds(led_cache_[want]);
        }
    }
    receivers_.pump(now);
    const uint32_t changed = receivers_.take_presence_changes(now);
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if ((changed & (1u << slot)) != 0) {
            const bool online = receivers_.online(slot, now);
            Event e(*this, online ? "receiver_online" : "receiver_offline");
            e.w().kv("slot", slot + 1);
        }
    }
}

void Router::handle_radio_rx(const RadioData& data) {
    const ReceiverHub::RxResult r = receivers_.on_radio_rx(data, now_ms());
    if (r.slot < 0 || !r.leds_changed) {
        return;
    }
    led_cache_[r.slot] = r.leds;
    if (r.slot == receivers_.selected()) {
        usb::set_leds(r.leds);
    }
    Event e(*this, "led_output");
    e.w().kv("slot", r.slot + 1).kv("leds", r.leds).kv("via", "receiver");
}

bool Router::new_binding(int slot, const uint8_t mac[6], slots::ReceiverBinding* binding,
                         dongle::BindRequest* request) {
    if (receivers_.ensure_radio() != ESP_OK || receivers_.epoch() == 0) {
        return false;
    }
    *binding = slots::ReceiverBinding{};
    binding->present = true;
    std::memcpy(binding->mac, mac, 6);
    esp_fill_random(binding->key, sizeof(binding->key));
    binding->channel = ReceiverHub::kChannel;
    *request = dongle::BindRequest{};
    receivers_.router_mac(request->router_mac);
    request->channel = binding->channel;
    request->slot = static_cast<uint8_t>(slot);
    std::memcpy(request->key, binding->key, sizeof(request->key));
    request->router_epoch = receivers_.epoch();
    return true;
}

void Router::finish_binding(int slot, const slots::ReceiverBinding& binding) {
    const uint32_t now = now_ms();
    if (link_.snapshot(now).pairing_slot == slot) {
        link_.request_cancel_pairing(now);  // the slot is a receiver now, not a BLE pairing target
    }
    receivers_.bind(slot, binding);
    link_.set_slot_receiver(slot, true);
    drain_actions();
}

void Router::handle_receiver_attached(const ReceiverUsbData& r) {
    const uint32_t now = now_ms();
    Event e(*this, "receiver_attached");
    e.w().kv("source", r.source).kv_bool("identity", r.identity_ok);
    if (!r.identity_ok) {
        indicator::flash_error();
        e.w().kv("result", "unreadable").kv("hint", "flash the receiver firmware that matches this router");
        return;
    }
    e.w().key("mac").mac(r.identity.mac).kv_bool("bound", r.identity.bound);
    uint8_t our_mac[6];
    receivers_.router_mac(our_mac);
    const int known = receivers_.slot_of(r.identity.mac);
    if (known >= 0 && r.identity.bound && r.identity.slot == known &&
        std::memcmp(r.identity.router_mac, our_mac, 6) == 0) {
        e.w().kv("result", "already_bound").kv("slot", known + 1);
        return;
    }
    const int slot = link_.snapshot(now).active_slot;
    if (link_.slot_occupied(slot) && slot != known) {
        indicator::flash_error();
        e.w().kv("result", "refused").kv("slot", slot + 1);
        e.w().kv("hint", "select an empty slot (or clear this one), then plug the receiver in again");
        return;
    }
    if (pending_bind_.active) {
        e.w().kv("result", "busy");
        return;
    }
    dongle::BindRequest request;
    PendingBind pending;
    if (!new_binding(slot, r.identity.mac, &pending.binding, &request)) {
        indicator::flash_error();
        e.w().kv("result", "radio_unavailable");
        return;
    }
    const esp_err_t err = usb::bind_receiver(r.source, request);
    std::memset(request.key, 0, sizeof(request.key));
    if (err != ESP_OK) {
        indicator::flash_error();
        e.w().kv("result", "bind_not_started");
        return;
    }
    pending.active = true;
    pending.slot = slot;
    pending.stale_slot = known >= 0 && known != slot ? known : -1;
    pending_bind_ = pending;
    e.w().kv("result", "binding").kv("slot", slot + 1);
}

void Router::handle_receiver_bound(const ReceiverUsbData& r) {
    PendingBind pending = pending_bind_;
    pending_bind_ = PendingBind{};
    if (!pending.active || r.slot != pending.slot) {
        return;  // cancelled (slot cleared meanwhile) or not ours
    }
    bool ok = r.bind_ok && std::memcmp(r.identity.mac, pending.binding.mac, 6) == 0;
    if (ok && pending.stale_slot >= 0) {
        receivers_.unbind(pending.stale_slot);  // before bind(): one MAC, one slot
        link_.request_clear(pending.stale_slot, now_ms());
        drain_actions();
    }
    const esp_err_t err = ok ? slots::set_receiver(pending.slot, pending.binding) : ESP_FAIL;
    ok = ok && err == ESP_OK;
    if (ok) {
        finish_binding(pending.slot, pending.binding);
    } else {
        indicator::flash_error();
    }
    std::memset(pending.binding.key, 0, sizeof(pending.binding.key));
    Event e(*this, ok ? "receiver_bound" : "receiver_bind_failed");
    e.w().kv("slot", pending.slot + 1).key("mac").mac(pending.binding.mac);
    if (!ok) {
        e.w().kv("reason", !r.bind_ok ? "receiver_did_not_confirm" : "store_failed");
    } else if (pending.stale_slot >= 0) {
        e.w().kv("moved_from", pending.stale_slot + 1);
    }
}

// ---- commands -----------------------------------------------------------------

void Router::write_reply(const char* line) {
    // Replies go back where the command came from; the UART always sees them
    // too, so a bench log is complete.
    console::write_line(line);
    if (command_origin_ == kOriginBle) {
        ble::serial_write_line(line);
    }
}

void Router::reply_ok(uint32_t id, const char* result_json) {
    static char line[4096];
    std::snprintf(line, sizeof(line), "@{\"id\":%lu,\"ok\":true,\"result\":%s}", static_cast<unsigned long>(id),
                  result_json == nullptr ? "{}" : result_json);
    write_reply(line);
}

void Router::reply_error(uint32_t id, const char* error) {
    char buf[160];
    JsonWriter w(buf, sizeof(buf));
    w.str(error);
    char line[200];
    std::snprintf(line, sizeof(line), "@{\"id\":%lu,\"ok\":false,\"error\":%s}", static_cast<unsigned long>(id), buf);
    write_reply(line);
}

void Router::swap_slots(int a, int b) {
    // Settle queued link actions first: they name slots by their old numbers.
    drain_actions();
    const uint32_t now = now_ms();
    const int applied_before = link_.snapshot(now).applied_slot;
    slots::swap(a, b);
    link_.swap_slots(a, b);
    receivers_.swap(a, b);
    std::swap(led_cache_[a], led_cache_[b]);
    auto remap = [a, b](int& s) {
        if (s == a) {
            s = b;
        } else if (s == b) {
            s = a;
        }
    };
    remap(committed_slot_);
    remap(previous_slot_);
    const LinkSnapshot s = link_.snapshot(now);
    slots::save_active_slot(s.active_slot);
    if (applied_before == a || applied_before == b) {
        // Same identity, new slot number: the name follows the number.
        ble::set_device_name(slots::name(s.applied_slot));
    }
    Event e(*this, "slots_swapped");
    e.w().kv("a", a + 1).kv("b", b + 1).kv("active_slot", s.active_slot + 1);
}

void Router::write_stats(JsonWriter& w) {
    w.begin_object();
    w.kv("usb_inputs", usb_inputs_).kv("usb_transfer_errors", usb_transfer_errors_);
    w.kv("queue_drops", g_queue_drops.load());
    w.kv("notifies", notifies_).kv("notify_no_buffers", notify_no_buffers_).kv("notify_errors", notify_errors_);
    w.kv("not_subscribed", not_subscribed_).kv("inputs_while_unlinked", inputs_while_unlinked_);
    const SchedulerStats& s = scheduler_.stats();
    w.key("scheduler").begin_object();
    w.kv("depth", static_cast<uint32_t>(scheduler_.depth())).kv("max_depth", s.max_depth);
    w.kv("per_interval", scheduler_.reports_per_interval());
    w.kv("keyboard_overwritten", s.keyboard_overwritten).kv("mouse_merged", s.mouse_merged);
    w.kv("mouse_frames_overwritten", s.mouse_frames_overwritten).kv("mouse_deadline_sends", s.mouse_deadline_sends);
    w.end_object();
    w.key("latency_us").begin_object();
    for (int k = 0; k < 3; ++k) {
        const LatencyStats& l = latency_[k];
        w.key(kind_name(static_cast<ReportKind>(k))).begin_object();
        w.kv("count", l.count).kv("max", l.max_us);
        w.kv("mean", l.count == 0 ? 0u : static_cast<uint32_t>(l.sum_us / l.count));
        w.key("buckets").begin_array();
        for (uint32_t b : l.buckets) {
            w.unum(b);
        }
        w.end_array();
        w.end_object();
    }
    w.key("bucket_edges").begin_array();
    for (uint32_t edge : kLatencyEdgesUs) {
        w.unum(edge);
    }
    w.end_array();
    w.end_object();
    w.end_object();
}

void Router::write_state(JsonWriter& w) {
    const uint32_t now = now_ms();
    const LinkSnapshot s = link_.snapshot(now);
    w.begin_object();
    w.kv("fw", kFirmwareVersion).kv("uptime_ms", now);

    w.key("link").begin_object();
    w.kv("phase", link_phase_name(s.phase)).kv("active_slot", s.active_slot + 1).kv("ui_slot", s.ui_slot + 1);
    w.kv("adv_slot", s.adv_slot + 1).kv_bool("adv_pairing", s.adv_pairing).kv_bool("adv_fast", s.adv_fast);
    w.kv("pairing_slot", s.pairing_slot + 1).kv("pairing_remaining_ms", s.pairing_remaining_ms);
    w.kv("last_drop", drop_reason_name(s.last_drop)).kv_bool("active_receiver", s.active_receiver);
    w.kv("pair_io", pair_io_ == PairIo::kAuto ? "auto" : pair_io_ == PairIo::kKeyboard ? "keyboard" : "none");
    w.end_object();

    w.key("conn").begin_object();
    w.kv_bool("up", conn_.up);
    if (conn_.up) {
        w.kv("slot", s.conn_slot + 1).kv("handle", conn_.handle).key("peer").address(conn_.peer);
        w.kv("peer_type", conn_.peer_type).kv_bool("encrypted", conn_.encrypted);
        w.kv_bool("authenticated", conn_.authenticated).kv_bool("bonded", conn_.bonded);
        w.kv("key_size", conn_.key_size).kv("interval_us", static_cast<uint32_t>(conn_.interval) * 1250);
        w.kv("latency", conn_.latency).kv("timeout_ms", static_cast<uint32_t>(conn_.timeout) * 10);
        w.kv("mtu", conn_.mtu).kv("protocol", ble::boot_protocol() ? "boot" : "report");
        w.key("subscribed").begin_object();
        w.kv_bool("keyboard", ble::subscribed(ReportKind::kKeyboard));
        w.kv_bool("mouse", ble::subscribed(ReportKind::kMouse));
        w.kv_bool("consumer", ble::subscribed(ReportKind::kConsumer));
        w.end_object();
    }
    w.end_object();

    w.key("slots").begin_array();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        const slots::SlotInfo info = slots::info(slot);
        w.begin_object();
        w.kv("slot", slot + 1).kv("name", slots::name(slot)).kv("color", slots::color(slot));
        w.kv("label", info.label).key("address").address(info.address);
        w.kv_bool("paired", info.paired).kv("generation", info.generation);
        if (info.paired) {
            w.key("peer").address(info.peer).kv("peer_type", info.peer_type);
            w.kv_bool("authenticated", info.authenticated).kv_bool("sc", info.secure_connections);
            w.kv("cccds", info.cccd_count).kv("gatt_version", info.gatt_version);
        }
        if (info.receiver) {
            w.kv_bool("receiver", true).key("receiver_mac").mac(info.receiver_mac);
            w.kv("receiver_power", dongle::tx_level_name(info.receiver_tx_level));
            w.kv_bool("receiver_online", receivers_.online(slot, now));
        }
        w.kv("leds", led_cache_[slot]);
        w.end_object();
    }
    w.end_array();

    w.key("input").begin_object();
    w.kv_bool("passkey_capture", pipeline_.passkey_capture()).kv("passkey_digits", pipeline_.passkey_digits());
    w.kv("hotkeys_off_ms", pipeline_.bypass_remaining_ms(now_ms())).kv("previous_slot", previous_slot_ + 1);
    const KeyboardState& kb = pipeline_.forwarded_keyboard();
    w.key("keyboard").begin_object().kv("modifiers", kb.modifiers).key("keys").begin_array();
    for (uint8_t k : kb.keys) {
        if (k != 0) {
            w.unum(k);
        }
    }
    w.end_array().end_object();
    w.kv("buttons", pipeline_.forwarded_buttons()).kv("consumer", pipeline_.forwarded_consumer());
    w.kv("extra_buttons", pipeline_.extra_button_mode() == ExtraButtonMode::kMouse ? "mouse" : "consumer");
    w.end_object();

    usb::InterfaceInfo interfaces[InputPipeline::kMaxSources];
    const size_t count = usb::list(interfaces, InputPipeline::kMaxSources);
    int keyboards = 0;
    int mice = 0;
    for (size_t i = 0; i < count; ++i) {
        keyboards += interfaces[i].keyboard ? 1 : 0;
        mice += interfaces[i].mouse ? 1 : 0;
    }
    w.key("usb").begin_object();
    w.kv_bool("hub_support", usb::hub_support()).kv("interfaces", static_cast<uint32_t>(count));
    w.kv("keyboards", keyboards).kv("mice", mice);
    w.end_object();

    w.key("config").begin_object();
    w.kv("settle_ms", config_.settle_ms).kv("cooldown_ms", config_.cooldown_ms);
    w.end_object();
    w.end_object();
}

void Router::inject_state(const KeyboardState& keyboard) {
    DecodedInput input;
    input.has_keyboard = true;
    input.keyboard = keyboard;
    handle_usb_input(InputPipeline::kInjectedSource, input, now_us());
}

void Router::inject_tap(uint8_t modifiers, uint8_t key) {
    KeyboardState down;
    down.modifiers = modifiers;
    down.keys[0] = key;
    inject_state(down);
    inject_state(KeyboardState{});
}

bool char_to_usage(char c, uint8_t* modifiers, uint8_t* key) {
    *modifiers = 0;
    if (c >= 'a' && c <= 'z') {
        *key = static_cast<uint8_t>(0x04 + (c - 'a'));
    } else if (c >= 'A' && c <= 'Z') {
        *key = static_cast<uint8_t>(0x04 + (c - 'A'));
        *modifiers = 0x02;
    } else if (c >= '1' && c <= '9') {
        *key = static_cast<uint8_t>(0x1E + (c - '1'));
    } else if (c == '0') {
        *key = 0x27;
    } else if (c == ' ') {
        *key = 0x2C;
    } else if (c == '-') {
        *key = 0x2D;
    } else if (c == '=') {
        *key = 0x2E;
    } else if (c == ',') {
        *key = 0x36;
    } else if (c == '.') {
        *key = 0x37;
    } else if (c == '/') {
        *key = 0x38;
    } else if (c == ';') {
        *key = 0x33;
    } else {
        return false;
    }
    return true;
}

long parse_number(const char* text) {
    return std::strtol(text, nullptr, 0);
}

void Router::inject(uint32_t id, int argc, char** argv, const char* rest) {
    if (argc < 2) {
        reply_error(id, "inject key|keys|text|mouse|consumer|release ...");
        return;
    }
    const char* what = argv[1];
    if (std::strcmp(what, "key") == 0 && argc >= 3) {
        inject_tap(argc >= 4 ? static_cast<uint8_t>(parse_number(argv[3])) : 0,
                   static_cast<uint8_t>(parse_number(argv[2])));
    } else if (std::strcmp(what, "keys") == 0 && argc >= 3) {
        KeyboardState state;
        state.modifiers = static_cast<uint8_t>(parse_number(argv[2]));
        for (int i = 3; i < argc && i - 3 < kMaxKeys; ++i) {
            state.keys[static_cast<size_t>(i - 3)] = static_cast<uint8_t>(parse_number(argv[i]));
        }
        inject_state(state);
    } else if (std::strcmp(what, "text") == 0 && rest != nullptr) {
        for (const char* p = rest; *p != '\0'; ++p) {
            if (p[0] == '\\' && p[1] == 'n') {
                inject_tap(0, usage::kEnter);
                ++p;
                continue;
            }
            uint8_t modifiers = 0;
            uint8_t key = 0;
            if (char_to_usage(*p, &modifiers, &key)) {
                inject_tap(modifiers, key);
            }
        }
    } else if (std::strcmp(what, "mouse") == 0 && argc >= 4) {
        DecodedInput input;
        input.has_mouse = true;
        input.mouse.x = static_cast<int32_t>(parse_number(argv[2]));
        input.mouse.y = static_cast<int32_t>(parse_number(argv[3]));
        input.mouse.wheel = argc >= 5 ? static_cast<int32_t>(parse_number(argv[4])) : 0;
        input.mouse.buttons = argc >= 6 ? static_cast<uint8_t>(parse_number(argv[5])) : 0;
        handle_usb_input(InputPipeline::kInjectedSource, input, now_us());
    } else if (std::strcmp(what, "click") == 0 && argc >= 3) {
        DecodedInput input;
        input.has_mouse = true;
        input.mouse.buttons = static_cast<uint8_t>(parse_number(argv[2]));
        handle_usb_input(InputPipeline::kInjectedSource, input, now_us());
        input.mouse.buttons = 0;
        handle_usb_input(InputPipeline::kInjectedSource, input, now_us());
    } else if (std::strcmp(what, "consumer") == 0 && argc >= 3) {
        DecodedInput input;
        input.has_consumer = true;
        input.consumer = static_cast<uint16_t>(parse_number(argv[2]));
        handle_usb_input(InputPipeline::kInjectedSource, input, now_us());
        input.consumer = 0;
        handle_usb_input(InputPipeline::kInjectedSource, input, now_us());
    } else if (std::strcmp(what, "release") == 0) {
        DecodedInput input;
        input.has_keyboard = true;
        input.has_mouse = true;
        input.has_consumer = true;
        handle_usb_input(InputPipeline::kInjectedSource, input, now_us());
    } else {
        reply_error(id, "bad inject arguments");
        return;
    }
    reply_ok(id, nullptr);
}

int parse_slot(const char* text) {
    const long slot = std::strtol(text, nullptr, 10);
    return slot >= 1 && slot <= kSlotCount ? static_cast<int>(slot - 1) : -1;
}

void Router::handle_command(char* line) {
    // Remember where the arguments start for "inject text", which keeps spaces.
    char* argv[10] = {};
    int argc = 0;
    uint32_t id = 0;
    const char* text_rest = nullptr;
    char* cursor = line;
    while (*cursor != '\0' && argc < 10) {
        while (*cursor == ' ' || *cursor == '\t') {
            ++cursor;
        }
        if (*cursor == '\0') {
            break;
        }
        if (argc == 2 && ((std::strcmp(argv[0], "inject") == 0 && std::strcmp(argv[1], "text") == 0) ||
                          std::strcmp(argv[0], "label") == 0)) {
            text_rest = cursor;
            break;
        }
        argv[argc++] = cursor;
        while (*cursor != '\0' && *cursor != ' ' && *cursor != '\t') {
            ++cursor;
        }
        if (*cursor != '\0') {
            *cursor++ = '\0';
        }
        if (argc == 1 && argv[0][0] >= '0' && argv[0][0] <= '9') {
            id = static_cast<uint32_t>(std::strtoul(argv[0], nullptr, 10));
            argc = 0;
        }
    }
    if (argc == 0) {
        return;
    }
    const char* cmd = argv[0];
    const uint32_t now = now_ms();
    static char result[3584];

    if (std::strcmp(cmd, "hello") == 0) {
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("role", "router").kv("fw", kFirmwareVersion).kv("build", __DATE__ " " __TIME__);
        w.kv("uptime_ms", now).kv("protocol", 1).end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "state") == 0) {
        JsonWriter w(result, sizeof(result));
        write_state(w);
        if (!w.ok()) {
            reply_error(id, "state too large");
            return;
        }
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "stats") == 0) {
        if (argc >= 2 && std::strcmp(argv[1], "reset") == 0) {
            for (auto& l : latency_) {
                l = LatencyStats{};
            }
            usb_inputs_ = notifies_ = notify_no_buffers_ = notify_errors_ = not_subscribed_ = 0;
            inputs_while_unlinked_ = usb_transfer_errors_ = 0;
            g_queue_drops.store(0);
            receivers_.reset_stats();
        }
        JsonWriter w(result, sizeof(result));
        write_stats(w);
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "events") == 0) {
        uint32_t since = argc >= 2 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)) : 0;
        const uint32_t oldest = event_seq_ > kEventRing ? event_seq_ - kEventRing : 1;
        since = since < oldest ? oldest : since > event_seq_ ? event_seq_ : since;
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("oldest", oldest).key("events").begin_array();
        uint32_t seq = since;
        for (; seq < event_seq_; ++seq) {
            const size_t index = seq % kEventRing;
            if (w.size() + std::strlen(events_[index]) + 64 >= sizeof(result)) {
                break;
            }
            w.raw(events_[index]);
        }
        w.end_array().kv("next", seq).end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "history") == 0) {
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("total", history_count_).key("reports").begin_array();
        const uint32_t n = history_count_ < 24 ? history_count_ : 24;
        for (uint32_t i = history_count_ - n; i < history_count_; ++i) {
            const HistoryEntry& h = history_[i % kHistoryDepth];
            w.begin_object().kv("kind", kind_name(h.kind)).kv("ingress_us", h.ingress_us);
            w.kv("latency_us", h.sent_us - h.ingress_us);
            if (h.kind == ReportKind::kKeyboard) {
                w.kv("modifiers", h.modifiers).key("keys").hex(h.keys, kMaxKeys);
            } else if (h.kind == ReportKind::kMouse) {
                w.kv("buttons", h.buttons).kv("x", h.x).kv("y", h.y).kv("wheel", h.wheel);
            } else {
                w.kv("consumer", h.consumer);
            }
            w.end_object();
        }
        w.end_array().end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "usb") == 0) {
        usb::InterfaceInfo interfaces[InputPipeline::kMaxSources];
        const size_t count = usb::list(interfaces, InputPipeline::kMaxSources);
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv_bool("hub_support", usb::hub_support()).key("interfaces").begin_array();
        for (size_t i = 0; i < count; ++i) {
            const usb::InterfaceInfo& f = interfaces[i];
            w.begin_object().kv("source", f.source).kv("addr", f.device_address).kv("iface", f.interface);
            w.kv("vid", f.vid).kv("pid", f.pid).kv_bool("keyboard", f.keyboard).kv_bool("mouse", f.mouse);
            w.kv_bool("consumer", f.consumer).kv_bool("led", f.led_output).kv_bool("boot", f.boot_protocol);
            w.kv("reports", f.reports).kv("undecoded", f.undecoded).kv("transfer_errors", f.transfer_errors);
            w.kv("led_writes", f.led_writes).kv("led_failures", f.led_failures).end_object();
        }
        w.end_array().end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "receivers") == 0) {
        JsonWriter w(result, sizeof(result));
        receivers_.write(w, now);
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "receiver") == 0 && argc >= 4 && std::strcmp(argv[1], "issue") == 0) {
        // Wired binding through this console, for test benches: the tool passes
        // the returned blob to the receiver's own console ("bind HEX").
        const int slot = parse_slot(argv[2]);
        uint8_t mac[6];
        if (slot < 0 || !parse_mac(argv[3], mac)) {
            reply_error(id, "receiver issue N aa:bb:cc:dd:ee:ff");
            return;
        }
        if (link_.slot_occupied(slot) || receivers_.slot_of(mac) >= 0) {
            reply_error(id, "slot or receiver already bound; clear it first");
            return;
        }
        slots::ReceiverBinding binding;
        dongle::BindRequest request;
        if (!new_binding(slot, mac, &binding, &request) || slots::set_receiver(slot, binding) != ESP_OK) {
            reply_error(id, "radio or store unavailable");
            return;
        }
        finish_binding(slot, binding);
        uint8_t blob[dongle::kBindReportSize];
        dongle::encode_bind(request, blob, sizeof(blob));
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("slot", slot + 1).key("bind").hex(blob, sizeof(blob)).end_object();
        std::memset(blob, 0, sizeof(blob));
        std::memset(request.key, 0, sizeof(request.key));
        std::memset(binding.key, 0, sizeof(binding.key));
        {
            Event e(*this, "receiver_bound");
            e.w().kv("slot", slot + 1).key("mac").mac(mac).kv("via", "console");
        }
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "select") == 0 && argc >= 2) {
        const int slot = parse_slot(argv[1]);
        if (slot < 0) {
            reply_error(id, "slot must be 1-6");
            return;
        }
        link_.request_select(slot, false, now);
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "next") == 0) {
        link_.request_next(false, now);
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "pair") == 0) {
        if (argc >= 2) {
            if (std::strcmp(argv[1], "keyboard") == 0) {
                pair_io_ = PairIo::kKeyboard;
            } else if (std::strcmp(argv[1], "none") == 0) {
                pair_io_ = PairIo::kNone;
            } else {
                pair_io_ = PairIo::kAuto;
            }
        }
        link_.request_pair(now);
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "cancel") == 0) {
        link_.request_cancel_pairing(now);
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "label") == 0 && argc >= 2) {
        const int slot = parse_slot(argv[1]);
        if (slot < 0) {
            reply_error(id, "slot must be 1-6");
            return;
        }
        if (slots::set_label(slot, text_rest != nullptr ? text_rest : "") != ESP_OK) {
            reply_error(id, "store failed");
            return;
        }
        const slots::SlotInfo info = slots::info(slot);
        Event e(*this, "slot_labelled");
        e.w().kv("slot", slot + 1).kv("label", info.label);
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("slot", slot + 1).kv("label", info.label).end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "receiver") == 0 && argc >= 4 && std::strcmp(argv[1], "power") == 0) {
        const int slot = parse_slot(argv[2]);
        uint8_t level = 0;
        if (slot < 0 || !dongle::parse_tx_level(argv[3], &level)) {
            reply_error(id, "receiver power N low|default|high");
            return;
        }
        if (slots::set_receiver_tx_level(slot, level) != ESP_OK) {
            reply_error(id, "no receiver on that slot");
            return;
        }
        receivers_.set_tx_level(slot, level);
        Event e(*this, "receiver_power");
        e.w().kv("slot", slot + 1).kv("power", dongle::tx_level_name(level)).kv("dbm", dongle::kTxLevelDbm[level]);
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("slot", slot + 1).kv("power", dongle::tx_level_name(level));
        w.kv("dbm", dongle::kTxLevelDbm[level]).end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "color") == 0 && argc >= 3) {
        const int slot = parse_slot(argv[1]);
        const uint8_t color = palette::find(argv[2]);
        if (slot < 0) {
            reply_error(id, "slot must be 1-6");
            return;
        }
        if (color == palette::kNone) {
            reply_error(id, "colour must be red, green, blue, white, cyan, orange, purple or magenta");
            return;
        }
        const esp_err_t err = slots::set_color(slot, color);
        if (err == ESP_ERR_INVALID_STATE) {
            reply_error(id, "another slot has that colour");
            return;
        }
        if (err != ESP_OK) {
            reply_error(id, "store failed");
            return;
        }
        if (link_.snapshot(now).applied_slot == slot) {
            ble::set_device_name(slots::name(slot));  // advertising picks it up on its next start
        }
        Event e(*this, "slot_color");
        e.w().kv("slot", slot + 1).kv("color", slots::color(slot)).kv("name", slots::name(slot));
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("slot", slot + 1).kv("color", slots::color(slot)).kv("name", slots::name(slot)).end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "swap") == 0 && argc >= 3) {
        const int a = parse_slot(argv[1]);
        const int b = parse_slot(argv[2]);
        if (a < 0 || b < 0) {
            reply_error(id, "slots must be 1-6");
            return;
        }
        if (link_.snapshot(now).pairing_slot >= 0) {
            reply_error(id, "pairing in progress");
            return;
        }
        if (pending_bind_.active) {
            reply_error(id, "receiver binding in progress");
            return;
        }
        swap_slots(a, b);
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "clear") == 0) {
        const int slot = argc >= 2 ? parse_slot(argv[1]) : link_.snapshot(now).active_slot;
        if (slot < 0) {
            reply_error(id, "slot must be 1-6");
            return;
        }
        link_.request_clear(slot, now);
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "passkey") == 0 && argc >= 2) {
        if (!conn_.up || !pipeline_.passkey_capture()) {
            reply_error(id, "no passkey requested");
            return;
        }
        const esp_err_t err = ble::inject_passkey(conn_.handle, static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)));
        {
            Event e(*this, "passkey_submitted");
            e.w().kv("source", "console").kv_bool("ok", err == ESP_OK);
        }
        if (err == ESP_OK) {
            reply_ok(id, nullptr);
        } else {
            reply_error(id, "passkey injection failed");
        }
    } else if (std::strcmp(cmd, "inject") == 0) {
        inject(id, argc, argv, text_rest);
    } else if (std::strcmp(cmd, "config") == 0) {
        if (argc >= 3) {
            const long value = parse_number(argv[2]);
            if (std::strcmp(argv[1], "extra_buttons") == 0) {
                config_.extra_buttons = std::strcmp(argv[2], "mouse") == 0 ? 1 : 0;
                pipeline_.set_extra_button_mode(config_.extra_buttons == 1 ? ExtraButtonMode::kMouse
                                                                           : ExtraButtonMode::kConsumer);
            } else if (std::strcmp(argv[1], "settle_ms") == 0 && value >= 0 && value <= 5000) {
                config_.settle_ms = static_cast<uint16_t>(value);
            } else if (std::strcmp(argv[1], "cooldown_ms") == 0 && value >= 0 && value <= 5000) {
                config_.cooldown_ms = static_cast<uint16_t>(value);
            } else if (std::strcmp(argv[1], "hotkey_tap") == 0 &&
                       parse_hotkey_action(argv[2], &config_.hotkeys.tap)) {
            } else if (std::strcmp(argv[1], "hotkey_double_tap") == 0 &&
                       parse_hotkey_action(argv[2], &config_.hotkeys.double_tap)) {
            } else if (std::strcmp(argv[1], "hotkey_hold") == 0 &&
                       parse_hotkey_action(argv[2], &config_.hotkeys.hold)) {
            } else if (std::strcmp(argv[1], "hotkey_digits") == 0 &&
                       (std::strcmp(argv[2], "on") == 0 || std::strcmp(argv[2], "off") == 0)) {
                config_.hotkeys.digit_select = std::strcmp(argv[2], "on") == 0;
            } else if (std::strcmp(argv[1], "hotkey_keys") == 0 &&
                       (std::strcmp(argv[2], "both") == 0 || std::strcmp(argv[2], "scroll_lock") == 0 ||
                        std::strcmp(argv[2], "pause") == 0)) {
                config_.hotkeys.scroll_lock = std::strcmp(argv[2], "pause") != 0;
                config_.hotkeys.pause = std::strcmp(argv[2], "scroll_lock") != 0;
            } else {
                reply_error(id,
                            "config extra_buttons consumer|mouse | settle_ms N | cooldown_ms N | "
                            "hotkey_tap|hotkey_double_tap|hotkey_hold previous|next|bypass|pair_clear|none | "
                            "hotkey_digits on|off | hotkey_keys both|scroll_lock|pause");
                return;
            }
            pipeline_.set_hotkeys(config_.hotkeys);
            LinkTiming timing = link_.timing();
            timing.settle_ms = config_.settle_ms;
            timing.cooldown_ms = config_.cooldown_ms;
            link_.set_timing(timing);
            slots::save_config(config_);
        }
        JsonWriter w(result, sizeof(result));
        const HotkeyConfig& h = config_.hotkeys;
        w.begin_object().kv("extra_buttons", config_.extra_buttons == 1 ? "mouse" : "consumer");
        w.kv("settle_ms", config_.settle_ms).kv("cooldown_ms", config_.cooldown_ms);
        w.kv("hotkey_tap", hotkey_action_name(h.tap)).kv("hotkey_double_tap", hotkey_action_name(h.double_tap));
        w.kv("hotkey_hold", hotkey_action_name(h.hold)).kv("hotkey_digits", h.digit_select ? "on" : "off");
        w.kv("hotkey_keys", h.scroll_lock && h.pause ? "both" : h.scroll_lock ? "scroll_lock" : "pause");
        w.end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "reboot") == 0) {
        reply_ok(id, nullptr);
        uart_wait_tx_done(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), pdMS_TO_TICKS(500));
        esp_restart();
    } else if (std::strcmp(cmd, "factory_reset") == 0) {
        if (argc < 2 || std::strcmp(argv[1], "confirm") != 0) {
            reply_error(id, "factory_reset confirm");
            return;
        }
        slots::factory_reset();
        slots::save_active_slot(0);
        reply_ok(id, nullptr);
        uart_wait_tx_done(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), pdMS_TO_TICKS(500));
        esp_restart();
    } else if (std::strcmp(cmd, "help") == 0) {
        reply_ok(id,
                 "\"hello | state | stats [reset] | events [since] | history | usb | select N | next | "
                 "pair [auto|keyboard|none] | cancel | clear [N] | label N [TEXT] | swap A B | color N NAME | "
                 "receiver power N low|default|high | "
                 "passkey DIGITS | receivers | receiver issue N MAC | "
                 "inject key|keys|text|mouse|"
                 "click|consumer|release ... | config [k v] | reboot | factory_reset confirm\"");
    } else {
        reply_error(id, "unknown command; try help");
    }
}

void task(void*) {
    g_router->run();
}

}  // namespace

esp_err_t start() {
    g_queue = xQueueCreate(kQueueDepth, sizeof(RouterMsg));
    if (g_queue == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    g_router = new Router();
    if (g_router == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    // Core 1, above USB LED worker and console, below the USB host library.
    return xTaskCreatePinnedToCore(&task, "router", 8192, nullptr, 10, nullptr, 1) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void post(const RouterMsg& msg) {
    if (g_queue == nullptr || xQueueSend(g_queue, &msg, 0) != pdTRUE) {
        g_queue_drops.fetch_add(1);
    }
}

void post_ble(const BleEventData& event) {
    RouterMsg msg;
    msg.type = MsgType::kBle;
    msg.t_us = now_us();
    msg.ble = event;
    // Stack events matter more than a mouse sample: wait briefly rather than drop.
    if (g_queue == nullptr || xQueueSend(g_queue, &msg, pdMS_TO_TICKS(20)) != pdTRUE) {
        g_queue_drops.fetch_add(1);
    }
}

void post_command(const char* line, uint8_t origin) {
    RouterMsg msg;
    msg.type = MsgType::kCommand;
    msg.source = origin;
    std::snprintf(msg.text, sizeof(msg.text), "%s", line);
    if (g_queue == nullptr || xQueueSend(g_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
        g_queue_drops.fetch_add(1);
    }
}

void post_button(ButtonGesture gesture) {
    RouterMsg msg;
    msg.type = MsgType::kButton;
    msg.button = gesture;
    post(msg);
}

}  // namespace router
