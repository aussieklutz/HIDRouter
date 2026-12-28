#include "receiver.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "dongle_radio.hpp"
#include "driver/temperature_sensor.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "json_writer.hpp"
#include "nvs.h"
#include "router_core/dongle_link.hpp"
#include "router_core/slot_palette.hpp"
#include "status_led.hpp"
#include "usb_device.hpp"

namespace receiver {

namespace {

using router::JsonWriter;
using router::KeyboardState;
using router::kSlotCount;
namespace dongle = router::dongle;
namespace palette = router::palette;

constexpr const char* kTag = "receiver";
// Release builds pass -DHIDRTR_FW_VERSION=\"x.y.z\" -DHIDRTR_FW_MAJOR=x -DHIDRTR_FW_MINOR=y
// (.github/workflows/release.yml); major/minor also go to the router in every status.
#ifndef HIDRTR_FW_VERSION
#define HIDRTR_FW_VERSION "3.0.0-dev"
#endif
#ifndef HIDRTR_FW_MAJOR
#define HIDRTR_FW_MAJOR 3
#endif
#ifndef HIDRTR_FW_MINOR
#define HIDRTR_FW_MINOR 0
#endif
constexpr const char* kFirmwareVersion = HIDRTR_FW_VERSION;
constexpr uint8_t kFwMajor = HIDRTR_FW_MAJOR;
constexpr uint8_t kFwMinor = HIDRTR_FW_MINOR;
constexpr const char* kNamespace = "hidrx";
// Doze: wake every 100 ms for 10 ms. The router retries every 5 ms while the
// receiver dozes, so a frame lands within about one interval.
constexpr uint16_t kDozeIntervalMs = 100;
constexpr uint16_t kDozeWindowMs = 10;
// Receivers sit a desk's width from the router: 12 dBm leaves good margin
// (about -50 to -67 dBm at the router across a room) and draws much less
// transmit current than 20 dBm.
constexpr int kDefaultTxDbm = 12;
constexpr const char* kEpochNamespace = "hidrx_rf";
constexpr uint8_t kDefaultChannel = 1;
constexpr size_t kQueueDepth = 32;
constexpr size_t kEventRing = 48;
constexpr size_t kEventSize = 176;
constexpr size_t kReportRing = 128;

enum class MsgType : uint8_t { kRadioRx, kRadioSent, kUsbState, kBind, kUnbind, kCommand, kButtonLong };

struct Msg {
    MsgType type = MsgType::kCommand;
    uint32_t t_us = 0;
    uint8_t mac[6] = {};
    int8_t rssi = 0;
    bool delivered = false;
    uint8_t length = 0;
    uint8_t frame[dongle::kMaxFrame] = {};
    dongle::BindRequest bind;
    char via[8] = {};
    char text[192] = {};
};

QueueHandle_t g_queue = nullptr;
SemaphoreHandle_t g_identity_lock = nullptr;
dongle::Identity g_identity;
std::atomic<uint32_t> g_queue_drops{0};
std::atomic<bool> g_view_bound{false};
std::atomic<int> g_view_slot{-1};
std::atomic<uint8_t> g_view_color{router::palette::kNone};
std::atomic<bool> g_view_online{false};
std::atomic<bool> g_view_selected{false};
std::atomic<uint32_t> g_view_bound_at{0};

uint32_t now_ms() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

uint32_t now_us() {
    return static_cast<uint32_t>(esp_timer_get_time());
}

void post(Msg& msg, TickType_t wait = 0) {
    if (g_queue == nullptr || xQueueSend(g_queue, &msg, wait) != pdTRUE) {
        g_queue_drops.fetch_add(1);
    }
    std::memset(&msg.bind, 0, sizeof(msg.bind));
}

void radio_receive(const uint8_t mac[6], int rssi, const uint8_t* data, size_t len) {
    if (len > dongle::kMaxFrame) {
        return;
    }
    Msg msg;
    msg.type = MsgType::kRadioRx;
    msg.t_us = now_us();
    std::memcpy(msg.mac, mac, 6);
    msg.rssi = static_cast<int8_t>(rssi);
    msg.length = static_cast<uint8_t>(len);
    std::memcpy(msg.frame, data, len);
    post(msg);
}

void radio_sent(const uint8_t mac[6], bool delivered) {
    Msg msg;
    msg.type = MsgType::kRadioSent;
    std::memcpy(msg.mac, mac, 6);
    msg.delivered = delivered;
    post(msg);
}

bool parse_hex(const char* text, uint8_t* out, size_t len) {
    if (std::strlen(text) != len * 2) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        char byte[3] = {text[2 * i], text[2 * i + 1], '\0'};
        char* end = nullptr;
        const long v = std::strtol(byte, &end, 16);
        if (end != byte + 2) {
            return false;
        }
        out[i] = static_cast<uint8_t>(v);
    }
    return true;
}

struct ReportEntry {
    uint32_t seq = 0;
    uint32_t t_ms = 0;
    char kind = 'k';  // k keyboard, m mouse, c consumer
    uint8_t data[8] = {};
};

class Receiver {
public:
    void init();
    void run();

private:
    class Event {
    public:
        Event(Receiver& r, const char* name) : receiver_(r), w_(buf_, sizeof(buf_)) {
            w_.begin_object().kv("evt", name).kv("seq", r.event_seq_).kv("t", now_ms());
        }
        JsonWriter& w() { return w_; }
        ~Event() {
            w_.end_object();
            receiver_.store_event(buf_);
        }

    private:
        Receiver& receiver_;
        char buf_[kEventSize];
        JsonWriter w_;
    };
    void store_event(const char* json);

    void handle(Msg& msg);
    void on_radio(const Msg& msg);
    void bind(const dongle::BindRequest& request, const char* via);
    void unbind(const char* via);
    bool apply_binding();
    void flush_usb(uint32_t now);
    void send_status(uint32_t now);
    void publish();
    void record(char kind, const uint8_t* data, size_t len);
    bool usb_backlog() const;

    void handle_command(char* line);
    void reply_ok(uint32_t id, const char* result);
    void reply_error(uint32_t id, const char* error);
    void write_state(JsonWriter& w);

    dongle::ReceiverCore core_;
    dongle_radio::Cipher cipher_;
    dongle::ReplayGuard replay_;
    dongle_radio::FrameCounter counter_;
    bool bound_ = false;
    dongle::BindRequest binding_;
    uint8_t mac_[6] = {};
    bool was_online_ = false;
    bool was_selected_ = false;

    // Power.
    void update_power(uint32_t now);
    void adopt_identity();
    uint8_t color_ = 0xFF;  // palette index from the router (persisted); 0xFF: slot default
    bool power_eco_ = true;       // persisted: "config power eco|full"
    int tx_dbm_ = kDefaultTxDbm;  // set by the router (receiver power N ...), persisted
    bool tx_applied_ = false;
    bool dozing_ = false;
    uint32_t doze_since_ms_ = 0;
    uint64_t doze_total_ms_ = 0;
    uint32_t doze_entries_ = 0;
    temperature_sensor_handle_t tsens_ = nullptr;

    // Evidence.
    uint32_t event_seq_ = 1;
    char events_[kEventRing][kEventSize] = {};
    uint32_t report_seq_ = 1;
    ReportEntry reports_[kReportRing];
    int8_t rssi_ = 0;
    uint32_t frames_ = 0;
    uint32_t stale_ = 0;
    uint32_t auth_failures_ = 0;
    uint32_t replays_ = 0;
    uint32_t foreign_ = 0;
    uint32_t unbound_frames_ = 0;
    uint32_t status_sent_ = 0;
    uint32_t status_lost_ = 0;
    uint32_t usb_reports_ = 0;
    uint32_t wakeups_ = 0;
};

Receiver* g_receiver = nullptr;

void Receiver::store_event(const char* json) {
    std::snprintf(events_[event_seq_ % kEventRing], kEventSize, "%s", json);
    ++event_seq_;
    char line[kEventSize + 2];
    std::snprintf(line, sizeof(line), "@%s", json);
    usb::console_write_line(line);
}

// ---- binding --------------------------------------------------------------------

void Receiver::init() {
    dongle_radio::station_mac(mac_);
    if (counter_.begin(kEpochNamespace) != ESP_OK) {
        ESP_LOGE(kTag, "no epoch: the link cannot start");
    }
    core_.set_epoch(counter_.epoch());

    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) == ESP_OK) {
        uint8_t blob[dongle::kBindReportSize];
        size_t size = sizeof(blob);
        if (nvs_get_blob(handle, "bind", blob, &size) == ESP_OK && dongle::decode_bind(blob, size, &binding_)) {
            bound_ = true;
        }
        std::memset(blob, 0, sizeof(blob));
        nvs_close(handle);
    }
    if (bound_ && !apply_binding()) {
        bound_ = false;
    }
    if (!bound_) {
        dongle_radio::start(kDefaultChannel, &radio_receive, &radio_sent);  // so unbound frames are counted
    }
    if (nvs_open(kNamespace, NVS_READONLY, &handle) == ESP_OK) {
        uint8_t eco = 1;
        if (nvs_get_u8(handle, "power_eco", &eco) == ESP_OK) {
            power_eco_ = eco != 0;
        }
        nvs_get_u8(handle, "led_color", &color_);
        uint8_t tx = 0;
        if (nvs_get_u8(handle, "tx_dbm", &tx) == ESP_OK && tx >= 2 && tx <= 20) {
            tx_dbm_ = tx;
        }
        nvs_close(handle);
    }
    temperature_sensor_config_t tsens_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&tsens_config, &tsens_) != ESP_OK || temperature_sensor_enable(tsens_) != ESP_OK) {
        tsens_ = nullptr;
    }
    publish();
}

// The router moved this receiver to another slot number or changed its
// colour: take both over and remember them for the next boot.
void Receiver::adopt_identity() {
    const uint8_t slot = core_.slot();
    const uint8_t color = core_.color();
    if (!bound_ || slot < 1 || slot > kSlotCount || (slot - 1 == binding_.slot && color == color_)) {
        return;
    }
    const int from = binding_.slot + 1;
    binding_.slot = static_cast<uint8_t>(slot - 1);
    color_ = color;
    uint8_t blob[dongle::kBindReportSize];
    dongle::encode_bind(binding_, blob, sizeof(blob));
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_blob(handle, "bind", blob, sizeof(blob));
        nvs_set_u8(handle, "led_color", color_);
        nvs_commit(handle);
        nvs_close(handle);
    }
    std::memset(blob, 0, sizeof(blob));
    publish();
    Event e(*this, "slot_changed");
    e.w().kv("from", from).kv("slot", slot).kv("color", palette::valid(color) ? palette::kNames[color] : "");
}

void Receiver::update_power(uint32_t now) {
    // The router chooses the transmit power; remember it for the next boot.
    const uint8_t wanted = core_.tx_dbm();
    if (wanted >= 2 && wanted <= 20 && wanted != tx_dbm_) {
        tx_dbm_ = wanted;
        tx_applied_ = false;
        nvs_handle_t handle;
        if (nvs_open(kNamespace, NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_u8(handle, "tx_dbm", static_cast<uint8_t>(tx_dbm_));
            nvs_commit(handle);
            nvs_close(handle);
        }
        Event e(*this, "tx_power");
        e.w().kv("dbm", tx_dbm_);
    }
    if (!tx_applied_ && dongle_radio::started()) {
        tx_applied_ = dongle_radio::set_tx_power(tx_dbm_) == ESP_OK;
    }
    // Radio sleep when nothing needs it quickly: not selected, the computer
    // asleep or absent, the router silent, or not bound at all. Selection
    // reaches a dozing receiver within one wake interval (the router retries
    // inside the window) and wakes it here on the next pass.
    const bool doze = power_eco_ && dongle_radio::started() && (!bound_ || core_.wants_doze(now));
    if (doze == dozing_) {
        return;
    }
    if (dongle_radio::set_power_save(doze, kDozeIntervalMs, kDozeWindowMs) != ESP_OK) {
        return;
    }
    dozing_ = doze;
    core_.set_dozing(doze);
    if (doze) {
        doze_since_ms_ = now;
        ++doze_entries_;
    } else {
        doze_total_ms_ += now - doze_since_ms_;
    }
    Event e(*this, doze ? "doze" : "awake");
}

bool Receiver::apply_binding() {
    esp_err_t err = dongle_radio::start(binding_.channel, &radio_receive, &radio_sent);
    if (err == ESP_OK && dongle_radio::channel() != binding_.channel) {
        err = dongle_radio::set_channel(binding_.channel);
    }
    if (err == ESP_OK) {
        err = dongle_radio::add_peer(binding_.router_mac);
    }
    if (err != ESP_OK || !cipher_.set_key(binding_.key)) {
        ESP_LOGE(kTag, "binding not usable (%s)", esp_err_to_name(err));
        return false;
    }
    replay_.reset(binding_.router_epoch);
    core_.reset();
    return true;
}

void Receiver::bind(const dongle::BindRequest& request, const char* via) {
    uint8_t blob[dongle::kBindReportSize];
    dongle::encode_bind(request, blob, sizeof(blob));
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, "bind", blob, sizeof(blob));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    std::memset(blob, 0, sizeof(blob));
    if (err == ESP_OK) {
        binding_ = request;
        bound_ = apply_binding();
    }
    publish();
    Event e(*this, bound_ && err == ESP_OK ? "bound" : "bind_failed");
    e.w().kv("via", via).kv("slot", request.slot + 1).key("router").mac(request.router_mac);
    e.w().kv("channel", request.channel);
    if (err != ESP_OK) {
        e.w().kv("error", esp_err_to_name(err));
    }
    if (bound_) {
        g_view_bound_at = now_ms();
    }
}

void Receiver::unbind(const char* via) {
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_key(handle, "bind");
        nvs_commit(handle);
        nvs_close(handle);
    }
    const int slot = bound_ ? binding_.slot + 1 : 0;
    bound_ = false;
    cipher_.clear();
    std::memset(&binding_, 0, sizeof(binding_));
    core_.reset();  // releases everything on the USB side at the next flush
    publish();
    Event e(*this, "unbound");
    e.w().kv("via", via).kv("slot", slot);
}

void Receiver::publish() {
    dongle::Identity id;
    std::memcpy(id.mac, mac_, 6);
    id.fw_major = kFwMajor;
    id.fw_minor = kFwMinor;
    id.bound = bound_;
    if (bound_) {
        std::memcpy(id.router_mac, binding_.router_mac, 6);
        id.slot = binding_.slot;
        id.channel = binding_.channel;
    }
    xSemaphoreTake(g_identity_lock, portMAX_DELAY);
    g_identity = id;
    xSemaphoreGive(g_identity_lock);
    g_view_bound = bound_;
    g_view_slot = bound_ ? binding_.slot : -1;
    g_view_color = bound_ && palette::valid(color_) ? color_
                   : bound_ && binding_.slot < kSlotCount ? palette::kDefaults[binding_.slot]
                                                           : palette::kNone;
}

// ---- traffic -------------------------------------------------------------------------

void Receiver::on_radio(const Msg& msg) {
    if (!bound_) {
        ++unbound_frames_;
        return;
    }
    if (std::memcmp(msg.mac, binding_.router_mac, 6) != 0) {
        ++foreign_;
        return;
    }
    dongle::Header header;
    if (!dongle::decode_header(msg.frame, msg.length, &header) ||
        header.direction != dongle::Direction::kToReceiver) {
        ++auth_failures_;
        return;
    }
    if (!replay_.would_accept(header.epoch, header.counter)) {
        ++replays_;
        return;
    }
    uint8_t plain[dongle::kMaxMessage];
    size_t len = 0;
    if (!cipher_.open(msg.frame, msg.length, &header, plain, sizeof(plain), &len)) {
        ++auth_failures_;
        return;
    }
    replay_.commit(header.epoch, header.counter);
    rssi_ = msg.rssi;
    core_.note_router_epoch(header.epoch);
    dongle::MessageType type;
    if (!dongle::message_type(plain, len, &type)) {
        return;
    }
    if (type == dongle::MessageType::kUnbind) {
        unbind("router");
        return;
    }
    dongle::StateMessage state;
    if (type == dongle::MessageType::kState && dongle::decode_state(plain, len, &state)) {
        if (core_.on_state(state, now_ms())) {
            ++frames_;
            adopt_identity();
        } else {
            ++stale_;
        }
    }
}

void Receiver::record(char kind, const uint8_t* data, size_t len) {
    ReportEntry& e = reports_[report_seq_ % kReportRing];
    e = ReportEntry{};
    e.seq = report_seq_++;
    e.t_ms = now_ms();
    e.kind = kind;
    std::memcpy(e.data, data, len < sizeof(e.data) ? len : sizeof(e.data));
    ++usb_reports_;
}

bool Receiver::usb_backlog() const {
    KeyboardState kb;
    uint16_t consumer = 0;
    dongle::MouseOut mouse;
    return core_.pending_keyboard(&kb) || core_.pending_consumer(&consumer) ||
           core_.pending_mouse(usb::mouse_limit(), &mouse);
}

void Receiver::flush_usb(uint32_t now) {
    (void)now;
    if (core_.take_wake_request() && usb::suspended()) {
        const bool ok = usb::wake_host();
        wakeups_ += ok ? 1 : 0;
        Event e(*this, "wake_host");
        e.w().kv_bool("ok", ok).kv_bool("allowed", usb::remote_wakeup_allowed());
    }
    KeyboardState kb;
    if (core_.pending_keyboard(&kb) && usb::send_keyboard(kb)) {
        core_.keyboard_sent(kb);
        uint8_t data[8] = {kb.modifiers, 0};
        std::memcpy(data + 2, kb.keys.data(), router::kMaxKeys);
        record('k', data, sizeof(data));
    }
    uint16_t consumer = 0;
    if (core_.pending_consumer(&consumer) && usb::send_consumer(consumer)) {
        core_.consumer_sent(consumer);
        const uint8_t data[2] = {static_cast<uint8_t>(consumer), static_cast<uint8_t>(consumer >> 8)};
        record('c', data, sizeof(data));
    }
    dongle::MouseOut mouse;
    if (core_.pending_mouse(usb::mouse_limit(), &mouse) && usb::send_mouse(mouse)) {
        core_.mouse_sent(mouse);
        const uint8_t data[7] = {mouse.buttons,
                                 static_cast<uint8_t>(mouse.x),
                                 static_cast<uint8_t>(mouse.x >> 8),
                                 static_cast<uint8_t>(mouse.y),
                                 static_cast<uint8_t>(mouse.y >> 8),
                                 static_cast<uint8_t>(mouse.wheel),
                                 static_cast<uint8_t>(mouse.pan)};
        record('m', data, sizeof(data));
    }
}

void Receiver::send_status(uint32_t now) {
    if (!bound_ || !dongle_radio::started()) {
        return;
    }
    core_.set_usb(usb::leds(), usb::mounted(), usb::suspended(), usb::remote_wakeup_allowed());
    float celsius = 0;
    const bool have_temp = tsens_ != nullptr && temperature_sensor_get_celsius(tsens_, &celsius) == ESP_OK;
    core_.set_radio_info(have_temp ? static_cast<int8_t>(celsius + 0.5f) : dongle::kNoTemperature,
                         static_cast<uint8_t>(tx_dbm_));
    dongle::StatusMessage status;
    if (!core_.poll_status(now, &status)) {
        return;
    }
    status.fw_major = kFwMajor;
    status.fw_minor = kFwMinor;
    uint8_t msg[dongle::kMaxMessage];
    const size_t len = dongle::encode_status(status, msg, sizeof(msg));
    uint8_t frame[dongle::kMaxFrame];
    const size_t frame_len = cipher_.seal(counter_.next(dongle::Direction::kToRouter), msg, len, frame, sizeof(frame));
    if (frame_len > 0 && dongle_radio::send(binding_.router_mac, frame, frame_len) == ESP_OK) {
        ++status_sent_;
    } else {
        ++status_lost_;
    }
}

void Receiver::handle(Msg& msg) {
    switch (msg.type) {
        case MsgType::kRadioRx:
            on_radio(msg);
            break;
        case MsgType::kRadioSent:
            if (!msg.delivered) {
                ++status_lost_;
            }
            break;
        case MsgType::kUsbState:
            break;  // send_status() picks the change up
        case MsgType::kBind:
            bind(msg.bind, msg.via);
            std::memset(&msg.bind, 0, sizeof(msg.bind));
            break;
        case MsgType::kUnbind:
            unbind(msg.via);
            break;
        case MsgType::kButtonLong:
            unbind("button");
            break;
        case MsgType::kCommand:
            msg.text[sizeof(msg.text) - 1] = '\0';
            handle_command(msg.text);
            break;
    }
}

void Receiver::run() {
    {
        Event e(*this, "boot");
        e.w().kv("fw", kFirmwareVersion).kv("epoch", counter_.epoch()).kv_bool("bound", bound_);
        e.w().kv("reset_reason", static_cast<int>(esp_reset_reason()));
    }
    Msg msg;
    for (;;) {
        const uint32_t now = now_ms();
        uint32_t wait = core_.next_deadline_ms(now);
        if (usb_backlog() && usb::mounted() && !usb::suspended()) {
            wait = 1;  // an endpoint was busy: try again on the next USB frame
        }
        if (xQueueReceive(g_queue, &msg, pdMS_TO_TICKS(wait)) == pdTRUE) {
            handle(msg);
            for (int i = 0; i < 16 && xQueueReceive(g_queue, &msg, 0) == pdTRUE; ++i) {
                handle(msg);
            }
        }
        const uint32_t t = now_ms();
        core_.tick(t);
        flush_usb(t);
        update_power(t);
        send_status(t);

        const bool online = bound_ && core_.router_online(t);
        if (online != was_online_) {
            was_online_ = online;
            Event e(*this, online ? "router_online" : "router_offline");
        }
        if (core_.selected() != was_selected_) {
            was_selected_ = core_.selected();
            Event e(*this, was_selected_ ? "selected" : "deselected");
        }
        g_view_online = online;
        g_view_selected = online && core_.selected();
    }
}

// ---- console ---------------------------------------------------------------------------

void Receiver::reply_ok(uint32_t id, const char* result) {
    static char line[3600];
    std::snprintf(line, sizeof(line), "@{\"id\":%lu,\"ok\":true,\"result\":%s}", static_cast<unsigned long>(id),
                  result == nullptr ? "{}" : result);
    usb::console_write_line(line);
}

void Receiver::reply_error(uint32_t id, const char* error) {
    char buf[160];
    JsonWriter w(buf, sizeof(buf));
    w.str(error);
    char line[200];
    std::snprintf(line, sizeof(line), "@{\"id\":%lu,\"ok\":false,\"error\":%s}", static_cast<unsigned long>(id), buf);
    usb::console_write_line(line);
}

void Receiver::write_state(JsonWriter& w) {
    const uint32_t now = now_ms();
    w.begin_object().kv("fw", kFirmwareVersion).kv("uptime_ms", now).key("mac").mac(mac_);
    w.kv_bool("bound", bound_);
    if (bound_) {
        w.kv("slot", binding_.slot + 1).key("router").mac(binding_.router_mac).kv("channel", binding_.channel);
    }
    w.kv("epoch", counter_.epoch()).kv_bool("router_online", bound_ && core_.router_online(now));
    w.kv_bool("selected", core_.selected()).kv("rssi", rssi_);
    w.key("usb").begin_object();
    w.kv_bool("mounted", usb::mounted()).kv_bool("suspended", usb::suspended());
    w.kv_bool("remote_wakeup", usb::remote_wakeup_allowed()).kv("leds", usb::leds());
    w.kv_bool("boot_mouse", usb::mouse_limit() == 127);
    w.end_object();
    w.key("stats").begin_object();
    w.kv("frames", frames_).kv("stale", stale_).kv("auth_failures", auth_failures_).kv("replays", replays_);
    w.kv("foreign", foreign_).kv("unbound_frames", unbound_frames_).kv("hold_releases", core_.hold_releases());
    w.kv("status_sent", status_sent_).kv("status_lost", status_lost_).kv("usb_reports", usb_reports_);
    w.kv("wakeups", wakeups_).kv("queue_drops", g_queue_drops.load());
    w.end_object();
    w.key("power").begin_object();
    const uint64_t dozed = doze_total_ms_ + (dozing_ ? now - doze_since_ms_ : 0);
    w.kv("mode", power_eco_ ? "eco" : "full").kv_bool("dozing", dozing_);
    w.kv("doze_pct", now > 0 ? static_cast<uint32_t>(dozed * 100 / now) : 0u).kv("doze_entries", doze_entries_);
    w.kv("cpu_mhz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ).kv("tx_dbm", tx_dbm_);
    float celsius = 0;
    if (tsens_ != nullptr && temperature_sensor_get_celsius(tsens_, &celsius) == ESP_OK) {
        w.kv("temp_c", static_cast<int32_t>(celsius + 0.5f));
    }
    w.end_object();
    w.end_object();
}

void Receiver::handle_command(char* line) {
    char* argv[6] = {};
    int argc = 0;
    uint32_t id = 0;
    for (char* tok = std::strtok(line, " \t"); tok != nullptr && argc < 6; tok = std::strtok(nullptr, " \t")) {
        if (argc == 0 && id == 0 && tok[0] >= '0' && tok[0] <= '9') {
            id = static_cast<uint32_t>(std::strtoul(tok, nullptr, 10));
            continue;
        }
        argv[argc++] = tok;
    }
    if (argc == 0) {
        return;
    }
    static char result[3400];
    const char* cmd = argv[0];
    if (std::strcmp(cmd, "hello") == 0) {
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("role", "receiver").kv("fw", kFirmwareVersion).kv("build", __DATE__ " " __TIME__);
        w.kv("uptime_ms", now_ms()).kv("protocol", 1).key("mac").mac(mac_).kv_bool("bound", bound_);
        if (bound_) {
            w.kv("slot", binding_.slot + 1);
        }
        w.end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "state") == 0) {
        JsonWriter w(result, sizeof(result));
        write_state(w);
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "events") == 0) {
        uint32_t since = argc >= 2 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)) : 0;
        const uint32_t oldest = event_seq_ > kEventRing ? event_seq_ - kEventRing : 1;
        since = since < oldest ? oldest : since > event_seq_ ? event_seq_ : since;
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("oldest", oldest).key("events").begin_array();
        uint32_t seq = since;
        for (; seq < event_seq_; ++seq) {
            const char* e = events_[seq % kEventRing];
            if (w.size() + std::strlen(e) + 64 >= sizeof(result)) {
                break;
            }
            w.raw(e);
        }
        w.end_array().kv("next", seq).end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "reports") == 0) {
        uint32_t since = argc >= 2 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)) : 0;
        const uint32_t oldest = report_seq_ > kReportRing ? report_seq_ - kReportRing : 1;
        since = since < oldest ? oldest : since > report_seq_ ? report_seq_ : since;
        JsonWriter w(result, sizeof(result));
        w.begin_object().kv("oldest", oldest).key("reports").begin_array();
        uint32_t seq = since;
        for (; seq < report_seq_ && w.size() + 96 < sizeof(result); ++seq) {
            const ReportEntry& e = reports_[seq % kReportRing];
            const char kind[2] = {e.kind, '\0'};
            w.begin_object().kv("seq", e.seq).kv("t", e.t_ms).kv("kind", kind);
            w.key("data").hex(e.data, e.kind == 'k' ? 8 : e.kind == 'm' ? 7 : 2).end_object();
        }
        w.end_array().kv("next", seq).end_object();
        reply_ok(id, result);
    } else if (std::strcmp(cmd, "bind") == 0 && argc >= 2) {
        // Wired binding from a bench PC: the blob comes from the router's
        // "receiver issue N MAC" command.
        uint8_t blob[dongle::kBindReportSize];
        dongle::BindRequest request;
        if (!parse_hex(argv[1], blob, sizeof(blob)) || !dongle::decode_bind(blob, sizeof(blob), &request)) {
            reply_error(id, "bind HEX (from the router's 'receiver issue')");
            return;
        }
        std::memset(blob, 0, sizeof(blob));
        std::memset(argv[1], 0, std::strlen(argv[1]));
        bind(request, "console");
        std::memset(&request, 0, sizeof(request));
        if (bound_) {
            reply_ok(id, nullptr);
        } else {
            reply_error(id, "bind failed");
        }
    } else if (std::strcmp(cmd, "unbind") == 0) {
        unbind("console");
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "config") == 0 && argc >= 3 && std::strcmp(argv[1], "led_order") == 0) {
        const bool rgb = std::strcmp(argv[2], "rgb") == 0;
        if (!rgb && std::strcmp(argv[2], "grb") != 0) {
            reply_error(id, "config led_order rgb|grb");
            return;
        }
        status_led::set_rgb_order(rgb);
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "config") == 0 && argc >= 3 && std::strcmp(argv[1], "power") == 0) {
        const bool eco = std::strcmp(argv[2], "eco") == 0;
        if (!eco && std::strcmp(argv[2], "full") != 0) {
            reply_error(id, "config power eco|full");
            return;
        }
        power_eco_ = eco;
        nvs_handle_t handle;
        if (nvs_open(kNamespace, NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_u8(handle, "power_eco", eco ? 1 : 0);
            nvs_commit(handle);
            nvs_close(handle);
        }
        update_power(now_ms());
        reply_ok(id, nullptr);
    } else if (std::strcmp(cmd, "bootloader") == 0) {
        reply_ok(id, nullptr);
        vTaskDelay(pdMS_TO_TICKS(50));
        usb::reboot_to_download_mode();
    } else if (std::strcmp(cmd, "reboot") == 0) {
        reply_ok(id, nullptr);
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_restart();
    } else if (std::strcmp(cmd, "help") == 0) {
        reply_ok(id,
                 "\"hello | state | events [since] | reports [since] | bind HEX | unbind | "
                 "config led_order rgb|grb | config power eco|full | bootloader | reboot\"");
    } else {
        reply_error(id, "unknown command; try help");
    }
}

void task(void*) {
    g_receiver->run();
}

}  // namespace

esp_err_t start() {
    g_identity_lock = xSemaphoreCreateMutex();
    g_queue = xQueueCreate(kQueueDepth, sizeof(Msg));
    g_receiver = new Receiver();
    if (g_identity_lock == nullptr || g_queue == nullptr || g_receiver == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    g_receiver->init();
    return xTaskCreatePinnedToCore(&task, "receiver", 6144, nullptr, 10, nullptr, 1) == pdPASS ? ESP_OK
                                                                                               : ESP_ERR_NO_MEM;
}

void notify(Wake wake) {
    if (wake == Wake::kUsbState) {
        Msg msg;
        msg.type = MsgType::kUsbState;
        post(msg);
    }
    // kUsbReady needs no message: the task polls every millisecond while a
    // report is waiting for the endpoint.
}

void post_command(const char* line) {
    Msg msg;
    msg.type = MsgType::kCommand;
    std::snprintf(msg.text, sizeof(msg.text), "%s", line);
    post(msg, pdMS_TO_TICKS(50));
}

void post_bind(const dongle::BindRequest& request, const char* via) {
    Msg msg;
    msg.type = MsgType::kBind;
    msg.bind = request;
    std::snprintf(msg.via, sizeof(msg.via), "%s", via);
    post(msg, pdMS_TO_TICKS(50));
}

void post_unbind(const char* via) {
    Msg msg;
    msg.type = MsgType::kUnbind;
    std::snprintf(msg.via, sizeof(msg.via), "%s", via);
    post(msg, pdMS_TO_TICKS(50));
}

void post_button_long() {
    Msg msg;
    msg.type = MsgType::kButtonLong;
    post(msg);
}

dongle::Identity identity() {
    dongle::Identity id;
    if (g_identity_lock != nullptr) {
        xSemaphoreTake(g_identity_lock, portMAX_DELAY);
        id = g_identity;
        xSemaphoreGive(g_identity_lock);
    }
    return id;
}

View view() {
    View v;
    v.bound = g_view_bound;
    v.slot = g_view_slot;
    v.color = g_view_color;
    v.router_online = g_view_online;
    v.selected = g_view_selected;
    v.bound_at_ms = g_view_bound_at;
    return v;
}

}  // namespace receiver
