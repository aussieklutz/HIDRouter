// C bridge for the router drivers. The C/C++ modules are compiled unchanged;
// this file translates their RouterMsg event stream and exposes the driver
// namespaces through a C API for the Rust orchestrator.

#include "psa/crypto.h"
#include "hidrouter_router_hal.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ble_hid.hpp"
#include "console.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "indicator.hpp"
#include "json_writer.hpp"
#include "nvs_flash.h"
#include "receivers.hpp"
#include "router.hpp"
#include "router_core/dongle_protocol.hpp"
#include "router_core/input_pipeline.hpp"
#include "slot_store.hpp"
#include "usb_input.hpp"

namespace {

constexpr size_t kQueueDepth = 48;

QueueHandle_t g_queue = nullptr;
std::atomic<uint32_t> g_drops{0};
router::ReceiverHub g_hub;

uint32_t now_us() {
    return static_cast<uint32_t>(esp_timer_get_time());
}

void post_event(const hal_router_event_t& event, TickType_t wait = 0) {
    if (g_queue == nullptr || xQueueSend(g_queue, &event, wait) != pdTRUE) {
        g_drops.fetch_add(1);
    }
}

void translate(const router::RouterMsg& msg, hal_router_event_t* out) {
    std::memset(out, 0, sizeof(*out));
    out->type = static_cast<uint8_t>(msg.type);
    out->t_us = msg.t_us;
    out->source = msg.source;
    switch (msg.type) {
        case router::MsgType::kUsbInput:
            out->has_keyboard = msg.input.has_keyboard;
            out->keyboard_rollover = msg.input.keyboard_rollover;
            out->modifiers = msg.input.keyboard.modifiers;
            std::memcpy(out->keys, msg.input.keyboard.keys.data(), HAL_MAX_KEYS);
            out->has_mouse = msg.input.has_mouse;
            out->buttons = msg.input.mouse.buttons;
            out->x = msg.input.mouse.x;
            out->y = msg.input.mouse.y;
            out->wheel = msg.input.mouse.wheel;
            out->pan = msg.input.mouse.pan;
            out->has_consumer = msg.input.has_consumer;
            out->consumer = msg.input.consumer;
            break;
        case router::MsgType::kUsbAttached:
            out->device_address = msg.usb.device_address;
            out->interface = msg.usb.interface;
            out->vid = msg.usb.vid;
            out->pid = msg.usb.pid;
            out->usb_keyboard = msg.usb.keyboard;
            out->usb_mouse = msg.usb.mouse;
            out->usb_consumer = msg.usb.consumer;
            out->usb_led_output = msg.usb.led_output;
            out->usb_boot_protocol = msg.usb.boot_protocol;
            break;
        case router::MsgType::kBle:
            out->ble_type = static_cast<uint8_t>(msg.ble.type);
            out->conn_handle = msg.ble.conn_handle;
            out->status = msg.ble.status;
            out->ble_slot = msg.ble.slot;
            out->value = msg.ble.value;
            out->flag_a = msg.ble.flag_a;
            out->flag_b = msg.ble.flag_b;
            out->flag_c = msg.ble.flag_c;
            out->key_size = msg.ble.key_size;
            out->interval = msg.ble.interval;
            out->latency = msg.ble.latency;
            out->timeout = msg.ble.timeout;
            out->peer_type = msg.ble.peer_type;
            std::memcpy(out->peer, msg.ble.peer, 6);
            break;
        case router::MsgType::kRadioRx:
        case router::MsgType::kRadioSent:
            std::memcpy(out->radio_mac, msg.radio.mac, 6);
            out->rssi = msg.radio.rssi;
            out->delivered = msg.radio.delivered;
            out->length = msg.radio.length;
            std::memcpy(out->frame, msg.radio.frame, msg.radio.length);
            break;
        case router::MsgType::kReceiverAttached:
        case router::MsgType::kReceiverBindResult:
            out->identity_ok = msg.receiver.identity_ok;
            std::memcpy(out->identity.mac, msg.receiver.identity.mac, 6);
            out->identity.fw_major = msg.receiver.identity.fw_major;
            out->identity.fw_minor = msg.receiver.identity.fw_minor;
            out->identity.bound = msg.receiver.identity.bound;
            std::memcpy(out->identity.router_mac, msg.receiver.identity.router_mac, 6);
            out->identity.slot = msg.receiver.identity.slot;
            out->identity.channel = msg.receiver.identity.channel;
            out->bind_ok = msg.receiver.bind_ok;
            out->bind_slot = msg.receiver.slot;
            break;
        case router::MsgType::kButton:
            out->button = static_cast<uint8_t>(msg.button);
            break;
        case router::MsgType::kCommand:
            std::memcpy(out->text, msg.text, sizeof(out->text));
            out->text[sizeof(out->text) - 1] = '\0';
            break;
        default:
            break;
    }
}

}  // namespace

// ---- RouterMsg producers used by the C modules -----------------------------

namespace router {

void post(const RouterMsg& msg) {
    hal_router_event_t event;
    translate(msg, &event);
    post_event(event, 0);
}

void post_ble(const BleEventData& data) {
    RouterMsg msg;
    msg.type = MsgType::kBle;
    msg.t_us = now_us();
    msg.ble = data;
    hal_router_event_t event;
    translate(msg, &event);
    post_event(event, pdMS_TO_TICKS(20));
}

void post_command(const char* line, uint8_t origin) {
    hal_router_event_t event;
    std::memset(&event, 0, sizeof(event));
    event.type = HAL_MSG_COMMAND;
    event.t_us = now_us();
    event.source = origin;
    std::snprintf(event.text, sizeof(event.text), "%s", line);
    post_event(event, pdMS_TO_TICKS(100));
}

void post_button(ButtonGesture gesture) {
    hal_router_event_t event;
    std::memset(&event, 0, sizeof(event));
    event.type = HAL_MSG_BUTTON;
    event.t_us = now_us();
    event.button = static_cast<uint8_t>(gesture);
    post_event(event, 0);
}

}  // namespace router

// ---- event queue -----------------------------------------------------------

extern "C" void hal_router_event_init(void) {
    if (g_queue == nullptr) {
        g_queue = xQueueCreate(kQueueDepth, sizeof(hal_router_event_t));
    }
}

extern "C" bool hal_router_event_wait(hal_router_event_t* out, uint32_t timeout_ms) {
    if (g_queue == nullptr) {
        return false;
    }
    return xQueueReceive(g_queue, out, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

extern "C" uint32_t hal_router_queue_drops(void) {
    return g_drops.load();
}

extern "C" void hal_router_reset_queue_drops(void) {
    g_drops.store(0);
}

// As in the C firmware: Bluetooth and Wi-Fi run on core 0, so input is handled
// on core 1. Bigger stack than there; the console's JSON buffers live on it.
extern "C" void hal_router_task_start(void (*task)(void*)) {
    if (xTaskCreatePinnedToCore(task, "router", 16384, nullptr, 10, nullptr, 1) == pdPASS) {
        vTaskDelete(nullptr);
    }
}

extern "C" uint32_t hal_now_ms(void) {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

extern "C" uint32_t hal_now_us(void) {
    return static_cast<uint32_t>(esp_timer_get_time());
}

extern "C" int hal_nvs_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    return err;
}

extern "C" void hal_random_bytes(uint8_t* out, size_t len) {
    esp_fill_random(out, len);
}

// ---- slot store ------------------------------------------------------------

extern "C" int hal_slots_init(void) {
    return router::slots::init();
}

extern "C" void hal_slots_install_ble_store(void) {
    router::slots::install_ble_store();
}

extern "C" const char* hal_slots_name(int slot) {
    return router::slots::name(slot);
}

extern "C" const char* hal_slots_color_name(int slot) {
    return router::slots::color(slot);
}

extern "C" uint8_t hal_slots_color_index(int slot) {
    return router::slots::color_index(slot);
}

extern "C" int hal_slots_set_color(int slot, uint8_t color) {
    return router::slots::set_color(slot, color);
}

extern "C" void hal_slots_info(int slot, hal_slot_info_t* out) {
    const router::slots::SlotInfo info = router::slots::info(slot);
    std::memset(out, 0, sizeof(*out));
    out->paired = info.paired;
    std::memcpy(out->address, info.address, 6);
    out->generation = info.generation;
    out->gatt_version = info.gatt_version;
    out->authenticated = info.authenticated;
    out->secure_connections = info.secure_connections;
    out->key_size = info.key_size;
    out->peer_type = info.peer_type;
    std::memcpy(out->peer, info.peer, 6);
    out->cccd_count = info.cccd_count;
    out->receiver = info.receiver;
    std::memcpy(out->receiver_mac, info.receiver_mac, 6);
    out->receiver_tx_level = info.receiver_tx_level;
    std::snprintf(out->label, sizeof(out->label), "%s", info.label);
}

extern "C" void hal_slots_paired_flags(uint8_t out[HAL_SLOT_COUNT]) {
    const std::array<bool, router::kSlotCount> flags = router::slots::paired_flags();
    for (int i = 0; i < HAL_SLOT_COUNT; ++i) {
        out[i] = flags[static_cast<size_t>(i)] ? 1 : 0;
    }
}

extern "C" void hal_slots_set_active(int slot) {
    router::slots::set_active(slot);
}

extern "C" int hal_slots_active(void) {
    return router::slots::active();
}

extern "C" void hal_slots_set_pairing_window(int slot) {
    router::slots::set_pairing_window(slot);
}

extern "C" int hal_slots_pairing_window(void) {
    return router::slots::pairing_window();
}

extern "C" int hal_slots_clear(int slot) {
    return router::slots::clear(slot);
}

extern "C" int hal_slots_set_gatt_version(int slot, uint16_t version) {
    return router::slots::set_gatt_version(slot, version);
}

extern "C" int hal_slots_set_label(int slot, const char* label) {
    return router::slots::set_label(slot, label);
}

extern "C" int hal_slots_swap(int a, int b) {
    return router::slots::swap(a, b);
}

extern "C" void hal_slots_receiver_flags(uint8_t out[HAL_SLOT_COUNT]) {
    const std::array<bool, router::kSlotCount> flags = router::slots::receiver_flags();
    for (int i = 0; i < HAL_SLOT_COUNT; ++i) {
        out[i] = flags[static_cast<size_t>(i)] ? 1 : 0;
    }
}

extern "C" void hal_slots_receiver(int slot, hal_receiver_binding_t* out) {
    const router::slots::ReceiverBinding binding = router::slots::receiver(slot);
    std::memset(out, 0, sizeof(*out));
    out->present = binding.present;
    std::memcpy(out->mac, binding.mac, 6);
    std::memcpy(out->key, binding.key, HAL_KEY_SIZE);
    out->channel = binding.channel;
    out->tx_level = binding.tx_level;
}

extern "C" int hal_slots_set_receiver(int slot, const hal_receiver_binding_t* binding) {
    router::slots::ReceiverBinding out;
    out.present = binding->present;
    std::memcpy(out.mac, binding->mac, 6);
    std::memcpy(out.key, binding->key, HAL_KEY_SIZE);
    out.channel = binding->channel;
    out.tx_level = binding->tx_level;
    return router::slots::set_receiver(slot, out);
}

extern "C" int hal_slots_set_receiver_tx_level(int slot, uint8_t level) {
    return router::slots::set_receiver_tx_level(slot, level);
}

extern "C" int hal_slots_load_active_slot(void) {
    return router::slots::load_active_slot();
}

extern "C" int hal_slots_save_active_slot(int slot) {
    return router::slots::save_active_slot(slot);
}

extern "C" void hal_slots_load_config(hal_config_t* out) {
    const router::slots::Config config = router::slots::load_config();
    out->extra_buttons = config.extra_buttons;
    out->settle_ms = config.settle_ms;
    out->cooldown_ms = config.cooldown_ms;
    out->hot_tap = static_cast<uint8_t>(config.hotkeys.tap);
    out->hot_double = static_cast<uint8_t>(config.hotkeys.double_tap);
    out->hot_hold = static_cast<uint8_t>(config.hotkeys.hold);
    out->hot_digits = config.hotkeys.digit_select;
    out->hot_scroll_lock = config.hotkeys.scroll_lock;
    out->hot_pause = config.hotkeys.pause;
}

extern "C" int hal_slots_save_config(const hal_config_t* config) {
    router::slots::Config out;
    out.extra_buttons = config->extra_buttons;
    out.settle_ms = config->settle_ms;
    out.cooldown_ms = config->cooldown_ms;
    out.hotkeys.tap = static_cast<router::HotkeyAction>(config->hot_tap);
    out.hotkeys.double_tap = static_cast<router::HotkeyAction>(config->hot_double);
    out.hotkeys.hold = static_cast<router::HotkeyAction>(config->hot_hold);
    out.hotkeys.digit_select = config->hot_digits;
    out.hotkeys.scroll_lock = config->hot_scroll_lock;
    out.hotkeys.pause = config->hot_pause;
    return router::slots::save_config(out);
}

extern "C" int hal_slots_factory_reset(void) {
    return router::slots::factory_reset();
}

// ---- USB host --------------------------------------------------------------

extern "C" int hal_usb_init(void) {
    return router::usb::init();
}

extern "C" void hal_usb_set_leds(uint8_t leds) {
    router::usb::set_leds(leds);
}

extern "C" size_t hal_usb_list(hal_usb_interface_t* out, size_t capacity) {
    router::usb::InterfaceInfo infos[HAL_MAX_SOURCES];
    const size_t count = router::usb::list(infos, HAL_MAX_SOURCES);
    const size_t n = count < capacity ? count : capacity;
    for (size_t i = 0; i < n; ++i) {
        const router::usb::InterfaceInfo& in = infos[i];
        hal_usb_interface_t& o = out[i];
        std::memset(&o, 0, sizeof(o));
        o.source = in.source;
        o.device_address = in.device_address;
        o.interface = in.interface;
        o.vid = in.vid;
        o.pid = in.pid;
        o.keyboard = in.keyboard;
        o.mouse = in.mouse;
        o.consumer = in.consumer;
        o.led_output = in.led_output;
        o.boot_protocol = in.boot_protocol;
        o.receiver = in.receiver;
        o.reports = in.reports;
        o.undecoded = in.undecoded;
        o.transfer_errors = in.transfer_errors;
        o.led_writes = in.led_writes;
        o.led_failures = in.led_failures;
    }
    return n;
}

extern "C" int hal_usb_bind_receiver(uint8_t source, const hal_bind_request_t* request) {
    router::dongle::BindRequest out;
    std::memcpy(out.router_mac, request->router_mac, 6);
    out.channel = request->channel;
    out.slot = request->slot;
    std::memcpy(out.key, request->key, HAL_KEY_SIZE);
    out.router_epoch = request->router_epoch;
    return router::usb::bind_receiver(source, out);
}

extern "C" bool hal_usb_hub_support(void) {
    return router::usb::hub_support();
}

// ---- BLE -------------------------------------------------------------------

extern "C" int hal_ble_init(void) {
    return router::ble::init();
}

extern "C" int hal_ble_apply_identity(const uint8_t address[6], const char* name) {
    return router::ble::apply_identity(address, name);
}

extern "C" int hal_ble_start_advertising(bool pairing, bool fast) {
    return router::ble::start_advertising(pairing, fast);
}

extern "C" void hal_ble_stop_advertising(void) {
    router::ble::stop_advertising();
}

extern "C" int hal_ble_terminate(uint16_t conn_handle, uint8_t hci_reason) {
    return router::ble::terminate(conn_handle, hci_reason);
}

extern "C" void hal_ble_configure_pairing(bool keyboard_io) {
    router::ble::configure_pairing(keyboard_io);
}

extern "C" int hal_ble_inject_passkey(uint16_t conn_handle, uint32_t passkey) {
    return router::ble::inject_passkey(conn_handle, passkey);
}

extern "C" int hal_ble_request_conn_params(uint16_t conn_handle, bool fallback) {
    return router::ble::request_conn_params(conn_handle, fallback);
}

extern "C" void hal_ble_indicate_service_changed(void) {
    router::ble::indicate_service_changed();
}

extern "C" uint8_t hal_ble_send(uint16_t conn_handle, const hal_outgoing_report_t* report) {
    router::OutgoingReport out;
    out.kind = static_cast<router::ReportKind>(report->kind);
    out.keyboard.modifiers = report->modifiers;
    std::memcpy(out.keyboard.keys.data(), report->keys, HAL_MAX_KEYS);
    out.mouse.buttons = report->buttons;
    out.mouse.x = report->x;
    out.mouse.y = report->y;
    out.mouse.wheel = report->wheel;
    out.mouse.pan = report->pan;
    out.consumer = report->consumer;
    return static_cast<uint8_t>(router::ble::send(conn_handle, out));
}

extern "C" bool hal_ble_subscribed(uint8_t kind) {
    return router::ble::subscribed(static_cast<router::ReportKind>(kind));
}

extern "C" void hal_ble_clear_subscriptions(void) {
    router::ble::clear_subscriptions();
}

extern "C" void hal_ble_serial_write_line(const char* line) {
    router::ble::serial_write_line(line);
}

extern "C" bool hal_ble_serial_active(void) {
    return router::ble::serial_active();
}

extern "C" uint32_t hal_ble_serial_drops(void) {
    return router::ble::serial_drops();
}

extern "C" void hal_ble_set_device_name(const char* name) {
    router::ble::set_device_name(name);
}

extern "C" bool hal_ble_boot_protocol(void) {
    return router::ble::boot_protocol();
}

// ---- indicator / console ---------------------------------------------------

extern "C" int hal_indicator_init(void) {
    return router::indicator::init();
}

extern "C" void hal_indicator_set_view(uint8_t mode, int slot) {
    router::indicator::View view;
    view.mode = static_cast<router::indicator::Mode>(mode);
    view.slot = slot;
    router::indicator::set_view(view);
}

extern "C" void hal_indicator_flash_error(void) {
    router::indicator::flash_error();
}

extern "C" int hal_console_init(void) {
    return router::console::init();
}

extern "C" void hal_console_write_line(const char* line) {
    router::console::write_line(line);
}

// ---- receiver hub ----------------------------------------------------------

extern "C" int hal_hub_begin(void) {
    return g_hub.begin();
}

extern "C" int hal_hub_ensure_radio(void) {
    return g_hub.ensure_radio();
}

extern "C" bool hal_hub_radio_up(void) {
    return g_hub.radio_up();
}

extern "C" uint32_t hal_hub_epoch(void) {
    return g_hub.epoch();
}

extern "C" void hal_hub_router_mac(uint8_t out[6]) {
    g_hub.router_mac(out);
}

extern "C" void hal_hub_bind(int slot, const hal_receiver_binding_t* binding) {
    router::slots::ReceiverBinding out;
    out.present = binding->present;
    std::memcpy(out.mac, binding->mac, 6);
    std::memcpy(out.key, binding->key, HAL_KEY_SIZE);
    out.channel = binding->channel;
    out.tx_level = binding->tx_level;
    g_hub.bind(slot, out);
}

extern "C" void hal_hub_unbind(int slot) {
    g_hub.unbind(slot);
}

extern "C" void hal_hub_swap(int a, int b) {
    g_hub.swap(a, b);
}

extern "C" void hal_hub_set_tx_level(int slot, uint8_t level) {
    g_hub.set_tx_level(slot, level);
}

extern "C" bool hal_hub_bound(int slot) {
    return g_hub.bound(slot);
}

extern "C" int hal_hub_slot_of(const uint8_t mac[6]) {
    return g_hub.slot_of(mac);
}

extern "C" void hal_hub_select(int slot) {
    g_hub.select(slot);
}

extern "C" int hal_hub_selected(void) {
    return g_hub.selected();
}

extern "C" void hal_hub_apply(const hal_pipeline_output_t* out, uint32_t t_us) {
    router::PipelineOutput o;
    o.keyboard_changed = out->keyboard_changed;
    o.keyboard.modifiers = out->modifiers;
    std::memcpy(o.keyboard.keys.data(), out->keys, HAL_MAX_KEYS);
    o.mouse_changed = out->mouse_changed;
    o.mouse.buttons = out->buttons;
    o.mouse.x = out->x;
    o.mouse.y = out->y;
    o.mouse.wheel = out->wheel;
    o.mouse.pan = out->pan;
    o.consumer_changed = out->consumer_changed;
    o.consumer = out->consumer;
    g_hub.apply(o, t_us);
}

extern "C" hal_hub_rx_result_t hal_hub_on_radio_rx(const uint8_t mac[6], int8_t rssi, const uint8_t* frame,
                                                   size_t len, uint32_t now_ms) {
    router::RadioData data;
    std::memcpy(data.mac, mac, 6);
    data.rssi = rssi;
    data.length = static_cast<uint8_t>(len);
    std::memcpy(data.frame, frame, len);
    const router::ReceiverHub::RxResult r = g_hub.on_radio_rx(data, now_ms);
    hal_hub_rx_result_t out;
    out.slot = r.slot;
    out.status = r.status;
    out.leds_changed = r.leds_changed;
    out.leds = r.leds;
    return out;
}

extern "C" void hal_hub_on_radio_sent(const uint8_t mac[6], bool delivered, uint32_t now_ms, uint32_t t_us) {
    router::RadioData data;
    std::memcpy(data.mac, mac, 6);
    data.delivered = delivered;
    g_hub.on_radio_sent(data, now_ms, t_us);
}

extern "C" void hal_hub_note_activity(uint32_t now_ms) {
    g_hub.note_activity(now_ms);
}

extern "C" void hal_hub_pump(uint32_t now_ms) {
    g_hub.pump(now_ms);
}

extern "C" uint32_t hal_hub_next_deadline_ms(uint32_t now_ms) {
    return g_hub.next_deadline_ms(now_ms);
}

extern "C" bool hal_hub_online(int slot, uint32_t now_ms) {
    return g_hub.online(slot, now_ms);
}

extern "C" uint32_t hal_hub_take_presence_changes(uint32_t now_ms) {
    return g_hub.take_presence_changes(now_ms);
}

extern "C" int hal_hub_json(char* out, size_t capacity, uint32_t now_ms) {
    router::JsonWriter writer(out, capacity);
    g_hub.write(writer, now_ms);
    if (!writer.ok()) {
        return -1;
    }
    return static_cast<int>(writer.size());
}

extern "C" void hal_hub_reset_stats(void) {
    g_hub.reset_stats();
}

extern "C" int hal_hub_stalls_json(char* out, size_t capacity, uint32_t now_ms) {
    router::JsonWriter writer(out, capacity);
    g_hub.write_stalls(writer, now_ms);
    if (!writer.ok()) {
        return -1;
    }
    return static_cast<int>(writer.size());
}

extern "C" int hal_hub_telemetry_json(char* out, size_t capacity, uint32_t now_ms, uint32_t since) {
    router::JsonWriter writer(out, capacity);
    g_hub.write_telemetry(writer, now_ms, since);
    if (!writer.ok()) {
        return -1;
    }
    return static_cast<int>(writer.size());
}

extern "C" void hal_hub_force_rate(uint8_t mbps) {
    g_hub.force_rate(mbps);
}

namespace {

template <typename Fn>
void bench(router::JsonWriter& w, const char* name, Fn fn) {
    constexpr int kRuns = 20;
    uint32_t first = 0;
    uint32_t least = UINT32_MAX;
    uint32_t sum = 0;
    for (int i = 0; i < kRuns; ++i) {
        const uint32_t from = now_us();
        fn();
        const uint32_t us = now_us() - from;
        first = i == 0 ? us : first;
        least = us < least ? us : least;
        sum += us;
    }
    w.key(name).begin_object().kv("first", first).kv("min", least).kv("mean", sum / kRuns).end_object();
}

}  // namespace

extern "C" int hal_bench_json(char* out, size_t capacity) {
    router::JsonWriter w(out, capacity);
    w.begin_object();
    const uint8_t key[16] = {1, 2, 3};
    uint8_t block[16] = {};
    uint8_t message[25] = {};
    uint8_t frame[80] = {};
    size_t length = 0;

    dongle_radio::Cipher cipher;
    cipher.set_key(key);
    router::dongle::Header header;
    header.epoch = 1;
    bench(w, "seal", [&] {
        ++header.counter;
        cipher.seal(header, message, sizeof(message), frame, sizeof(frame));
    });

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, 128);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECB_NO_PADDING);
    psa_key_id_t id = 0;
    psa_import_key(&attributes, key, sizeof(key), &id);
    bench(w, "psa_block", [&] {
        psa_cipher_encrypt(id, PSA_ALG_ECB_NO_PADDING, block, sizeof(block), frame, sizeof(frame), &length);
    });
    psa_destroy_key(id);

    void* memory = nullptr;
    bench(w, "malloc_256", [&] {
        memory = malloc(256);
        free(memory);
    });
    w.kv("cpu_mhz", static_cast<uint32_t>(CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ));
    w.end_object();
    return w.ok() ? static_cast<int>(w.size()) : -1;
}

extern "C" void hal_hub_reset_stalls(void) {
    g_hub.reset_stalls();
}
