//! Router application in Rust.
//!
//! Port of `firmware/router/main/router.cpp`. The proven drivers (USB host HID,
//! NimBLE HID, slot store, WS2812 indicator, UART console, receiver hub) are
//! compiled unchanged behind `hidrouter_router_hal`; the policy is the Rust
//! `hidrouter-core`.

use std::collections::VecDeque;
use std::ffi::{c_char, CStr, CString};
use std::time::Duration;

use hidrouter_core::key_watch::{KeyEvent, KeyWatch};
use hidrouter_core::dongle::{encode_bind, tx_level_name, BindRequest};
use hidrouter_core::hid::{usage, DecodedInput, KeyboardState};
use hidrouter_core::MAX_KEYS;
use hidrouter_core::input_pipeline::{
    hotkey_action_name, parse_hotkey_action, ControlAction, ExtraButtonMode, HotkeyAction, HotkeyConfig,
    InputPipeline, PasskeyAction, PipelineOutput,
};
use hidrouter_core::json::JsonWriter;
use hidrouter_core::link_controller::{
    drop_reason_name, link_phase_name, LinkAction, LinkActionType, LinkController, LinkPhase, LinkTiming,
};
use hidrouter_core::palette;
use hidrouter_core::report_scheduler::{
    OutgoingReport, ReportKind, ReportScheduler, SchedulerStats,
};
use hidrouter_core::SLOT_COUNT;

use esp_idf_svc::sys::hidrouter_router_hal as hal;

fn fw_version() -> &'static str {
    option_env!("HIDRTR_FW_VERSION").unwrap_or("0.0.0-dev")
}

// MsgType
const MSG_USB_INPUT: u8 = 0;
const MSG_USB_ATTACHED: u8 = 1;
const MSG_USB_DETACHED: u8 = 2;
const MSG_USB_ERROR: u8 = 3;
const MSG_BLE: u8 = 4;
const MSG_BUTTON: u8 = 5;
const MSG_COMMAND: u8 = 6;
const MSG_RADIO_RX: u8 = 7;
const MSG_RADIO_SENT: u8 = 8;
const MSG_RECEIVER_ATTACHED: u8 = 9;
const MSG_RECEIVER_BIND_RESULT: u8 = 10;

// BleEvent
const BLE_STACK_READY: u8 = 0;
const BLE_STACK_RESET: u8 = 1;
const BLE_ADVERTISING_STOPPED: u8 = 2;
const BLE_CONNECTED: u8 = 3;
const BLE_DISCONNECTED: u8 = 4;
const BLE_ENCRYPTION_CHANGED: u8 = 5;
const BLE_PASSKEY_REQUESTED: u8 = 6;
const BLE_PASSKEY_DISPLAYED: u8 = 7;
const BLE_NUMERIC_COMPARISON: u8 = 8;
const BLE_PAIRING_COMPLETE: u8 = 9;
const BLE_BOND_STORED: u8 = 10;
const BLE_BOND_DELETED: u8 = 11;
const BLE_BOND_REJECTED: u8 = 12;
const BLE_REPEAT_PAIRING: u8 = 13;
const BLE_SUBSCRIBE: u8 = 14;
const BLE_CONN_PARAMS_UPDATED: u8 = 15;
const BLE_LED_OUTPUT: u8 = 16;
const BLE_PROTOCOL_MODE: u8 = 17;
const BLE_MTU: u8 = 18;

const BUTTON_SHORT: u8 = 0;
const BUTTON_LONG_ARMED: u8 = 1;
const BUTTON_LONG: u8 = 2;

const IND_OFF: u8 = 0;
const IND_IDLE_UNPAIRED: u8 = 1;
const IND_ADVERTISING: u8 = 2;
const IND_PAIRING: u8 = 3;
const IND_PASSKEY: u8 = 4;
const IND_CONNECTED: u8 = 5;
const IND_SWITCHING: u8 = 6;

const SEND_SENT: u8 = 0;
const SEND_NO_BUFFERS: u8 = 1;
const SEND_NOT_SUBSCRIBED: u8 = 2;
const SEND_ERROR: u8 = 3;

const HCI_ERR_BASE: i32 = 0x200;
const BLE_ERR_REM_USER_CONN_TERM: u8 = 0x13;
const GATT_LAYOUT_VERSION: u16 = 2;
const ORIGIN_UART: u8 = 0;
const ORIGIN_BLE: u8 = 1;
const EVENT_RING: usize = 96;
const HISTORY_DEPTH: usize = 64;
const LATENCY_EDGES_US: [u32; 7] = [2000, 5000, 10000, 20000, 50000, 100000, 250000];

fn cstr_opt(ptr: *const c_char) -> String {
    if ptr.is_null() {
        String::new()
    } else {
        unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned()
    }
}

fn zero<T>() -> T {
    unsafe { std::mem::zeroed() }
}

fn hci_code(status: i32) -> i32 {
    if (HCI_ERR_BASE..HCI_ERR_BASE + 0x100).contains(&status) {
        status - HCI_ERR_BASE
    } else {
        -1
    }
}

fn hotkey_from_u8(value: u8) -> HotkeyAction {
    match value {
        1 => HotkeyAction::PreviousSlot,
        2 => HotkeyAction::NextSlot,
        3 => HotkeyAction::Bypass,
        4 => HotkeyAction::PairOrClear,
        _ => HotkeyAction::None,
    }
}

fn report_kind(kind: ReportKind) -> u8 {
    match kind {
        ReportKind::Keyboard => 0,
        ReportKind::Mouse => 1,
        ReportKind::Consumer => 2,
    }
}

fn json_escape(text: &str) -> String {
    let mut out = String::with_capacity(text.len() + 2);
    for c in text.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

#[allow(dead_code)]
mod hw {
    use super::hal;
    use std::ffi::{c_char, CStr};

    pub fn now_ms() -> u32 {
        unsafe { hal::hal_now_ms() }
    }

    pub fn now_us() -> u32 {
        unsafe { hal::hal_now_us() }
    }

    pub fn event_init() {
        unsafe { hal::hal_router_event_init() }
    }

    pub fn event_wait(ev: &mut hal::hal_router_event_t, timeout_ms: u32) -> bool {
        unsafe { hal::hal_router_event_wait(ev, timeout_ms) }
    }

    pub fn queue_drops() -> u32 {
        unsafe { hal::hal_router_queue_drops() }
    }

    pub fn reset_queue_drops() {
        unsafe { hal::hal_router_reset_queue_drops() }
    }

    pub fn nvs_init() -> i32 {
        unsafe { hal::hal_nvs_init() }
    }

    pub fn random_bytes(out: &mut [u8]) {
        unsafe { hal::hal_random_bytes(out.as_mut_ptr(), out.len()) }
    }

    pub fn slots_init() -> i32 {
        unsafe { hal::hal_slots_init() }
    }

    pub fn slots_install_ble_store() {
        unsafe { hal::hal_slots_install_ble_store() }
    }

    pub fn slots_name(slot: i32) -> String {
        super::cstr_opt(unsafe { hal::hal_slots_name(slot) })
    }

    pub fn slots_color_name(slot: i32) -> String {
        super::cstr_opt(unsafe { hal::hal_slots_color_name(slot) })
    }

    pub fn slots_color_index(slot: i32) -> u8 {
        unsafe { hal::hal_slots_color_index(slot) }
    }

    pub fn slots_set_color(slot: i32, color: u8) -> i32 {
        unsafe { hal::hal_slots_set_color(slot, color) }
    }

    pub fn slots_info(slot: i32, out: &mut hal::hal_slot_info_t) {
        unsafe { hal::hal_slots_info(slot, out) }
    }

    pub fn slots_paired_flags() -> [u8; 6] {
        let mut out = [0u8; 6];
        unsafe { hal::hal_slots_paired_flags(out.as_mut_ptr()) };
        out
    }

    pub fn slots_receiver_flags() -> [u8; 6] {
        let mut out = [0u8; 6];
        unsafe { hal::hal_slots_receiver_flags(out.as_mut_ptr()) };
        out
    }

    pub fn slots_set_active(slot: i32) {
        unsafe { hal::hal_slots_set_active(slot) }
    }

    pub fn slots_active() -> i32 {
        unsafe { hal::hal_slots_active() }
    }

    pub fn slots_set_pairing_window(slot: i32) {
        unsafe { hal::hal_slots_set_pairing_window(slot) }
    }

    pub fn slots_clear(slot: i32) -> i32 {
        unsafe { hal::hal_slots_clear(slot) }
    }

    pub fn slots_set_gatt_version(slot: i32, version: u16) -> i32 {
        unsafe { hal::hal_slots_set_gatt_version(slot, version) }
    }

    pub fn slots_set_label(slot: i32, label: &CStr) -> i32 {
        unsafe { hal::hal_slots_set_label(slot, label.as_ptr()) }
    }

    pub fn slots_swap(a: i32, b: i32) -> i32 {
        unsafe { hal::hal_slots_swap(a, b) }
    }

    pub fn slots_receiver(slot: i32, out: &mut hal::hal_receiver_binding_t) {
        unsafe { hal::hal_slots_receiver(slot, out) }
    }

    pub fn slots_set_receiver(slot: i32, binding: &hal::hal_receiver_binding_t) -> i32 {
        unsafe { hal::hal_slots_set_receiver(slot, binding) }
    }

    pub fn slots_set_receiver_tx_level(slot: i32, level: u8) -> i32 {
        unsafe { hal::hal_slots_set_receiver_tx_level(slot, level) }
    }

    pub fn slots_load_active_slot() -> i32 {
        unsafe { hal::hal_slots_load_active_slot() }
    }

    pub fn slots_save_active_slot(slot: i32) -> i32 {
        unsafe { hal::hal_slots_save_active_slot(slot) }
    }

    pub fn slots_load_config(out: &mut hal::hal_config_t) {
        unsafe { hal::hal_slots_load_config(out) }
    }

    pub fn slots_save_config(config: &hal::hal_config_t) -> i32 {
        unsafe { hal::hal_slots_save_config(config) }
    }

    pub fn slots_factory_reset() -> i32 {
        unsafe { hal::hal_slots_factory_reset() }
    }

    pub fn usb_init() -> i32 {
        unsafe { hal::hal_usb_init() }
    }

    pub fn usb_set_leds(leds: u8) {
        unsafe { hal::hal_usb_set_leds(leds) }
    }

    pub fn usb_list(out: &mut [hal::hal_usb_interface_t]) -> usize {
        unsafe { hal::hal_usb_list(out.as_mut_ptr(), out.len()) }
    }

    pub fn usb_bind_receiver(source: u8, request: &hal::hal_bind_request_t) -> i32 {
        unsafe { hal::hal_usb_bind_receiver(source, request) }
    }

    pub fn usb_hub_support() -> bool {
        unsafe { hal::hal_usb_hub_support() }
    }

    pub fn ble_init() -> i32 {
        unsafe { hal::hal_ble_init() }
    }

    pub fn ble_apply_identity(address: &[u8; 6], name: &CStr) -> i32 {
        unsafe { hal::hal_ble_apply_identity(address.as_ptr(), name.as_ptr()) }
    }

    pub fn ble_start_advertising(pairing: bool, fast: bool) -> i32 {
        unsafe { hal::hal_ble_start_advertising(pairing, fast) }
    }

    pub fn ble_stop_advertising() {
        unsafe { hal::hal_ble_stop_advertising() }
    }

    pub fn ble_terminate(conn: u16, reason: u8) -> i32 {
        unsafe { hal::hal_ble_terminate(conn, reason) }
    }

    pub fn ble_configure_pairing(keyboard_io: bool) {
        unsafe { hal::hal_ble_configure_pairing(keyboard_io) }
    }

    pub fn ble_inject_passkey(conn: u16, passkey: u32) -> i32 {
        unsafe { hal::hal_ble_inject_passkey(conn, passkey) }
    }

    pub fn ble_request_conn_params(conn: u16, fallback: bool) -> i32 {
        unsafe { hal::hal_ble_request_conn_params(conn, fallback) }
    }

    pub fn ble_indicate_service_changed() {
        unsafe { hal::hal_ble_indicate_service_changed() }
    }

    pub fn ble_send(conn: u16, report: &hal::hal_outgoing_report_t) -> u8 {
        unsafe { hal::hal_ble_send(conn, report) }
    }

    pub fn ble_subscribed(kind: u8) -> bool {
        unsafe { hal::hal_ble_subscribed(kind) }
    }

    pub fn ble_clear_subscriptions() {
        unsafe { hal::hal_ble_clear_subscriptions() }
    }

    pub fn ble_serial_write_line(line: &CStr) {
        unsafe { hal::hal_ble_serial_write_line(line.as_ptr()) }
    }

    pub fn ble_serial_active() -> bool {
        unsafe { hal::hal_ble_serial_active() }
    }

    pub fn ble_serial_drops() -> u32 {
        unsafe { hal::hal_ble_serial_drops() }
    }

    pub fn ble_set_device_name(name: &CStr) {
        unsafe { hal::hal_ble_set_device_name(name.as_ptr()) }
    }

    pub fn ble_boot_protocol() -> bool {
        unsafe { hal::hal_ble_boot_protocol() }
    }

    pub fn indicator_init() -> i32 {
        unsafe { hal::hal_indicator_init() }
    }

    pub fn indicator_set_view(mode: u8, slot: i32) {
        unsafe { hal::hal_indicator_set_view(mode, slot) }
    }

    pub fn indicator_flash_error() {
        unsafe { hal::hal_indicator_flash_error() }
    }

    pub fn console_init() -> i32 {
        unsafe { hal::hal_console_init() }
    }

    pub fn console_write_line(line: &CStr) {
        unsafe { hal::hal_console_write_line(line.as_ptr()) }
    }

    pub fn hub_begin() -> i32 {
        unsafe { hal::hal_hub_begin() }
    }

    pub fn hub_ensure_radio() -> i32 {
        unsafe { hal::hal_hub_ensure_radio() }
    }

    pub fn hub_radio_up() -> bool {
        unsafe { hal::hal_hub_radio_up() }
    }

    pub fn hub_epoch() -> u32 {
        unsafe { hal::hal_hub_epoch() }
    }

    pub fn hub_router_mac(out: &mut [u8; 6]) {
        unsafe { hal::hal_hub_router_mac(out.as_mut_ptr()) }
    }

    pub fn hub_bind(slot: i32, binding: &hal::hal_receiver_binding_t) {
        unsafe { hal::hal_hub_bind(slot, binding) }
    }

    pub fn hub_unbind(slot: i32) {
        unsafe { hal::hal_hub_unbind(slot) }
    }

    pub fn hub_swap(a: i32, b: i32) {
        unsafe { hal::hal_hub_swap(a, b) }
    }

    pub fn hub_set_tx_level(slot: i32, level: u8) {
        unsafe { hal::hal_hub_set_tx_level(slot, level) }
    }

    pub fn hub_bound(slot: i32) -> bool {
        unsafe { hal::hal_hub_bound(slot) }
    }

    pub fn hub_slot_of(mac: &[u8; 6]) -> i32 {
        unsafe { hal::hal_hub_slot_of(mac.as_ptr()) }
    }

    pub fn hub_select(slot: i32) {
        unsafe { hal::hal_hub_select(slot) }
    }

    pub fn hub_selected() -> i32 {
        unsafe { hal::hal_hub_selected() }
    }

    pub fn hub_apply(out: &hal::hal_pipeline_output_t, t_us: u32) {
        unsafe { hal::hal_hub_apply(out, t_us) }
    }

    pub fn hub_on_radio_rx(mac: &[u8; 6], rssi: i8, frame: &[u8], now_ms: u32) -> hal::hal_hub_rx_result_t {
        unsafe { hal::hal_hub_on_radio_rx(mac.as_ptr(), rssi, frame.as_ptr(), frame.len(), now_ms) }
    }

    pub fn hub_on_radio_sent(mac: &[u8; 6], delivered: bool, now_ms: u32, t_us: u32) {
        unsafe { hal::hal_hub_on_radio_sent(mac.as_ptr(), delivered, now_ms, t_us) }
    }

    pub fn hub_note_activity(now_ms: u32) {
        unsafe { hal::hal_hub_note_activity(now_ms) }
    }

    pub fn hub_pump(now_ms: u32) {
        unsafe { hal::hal_hub_pump(now_ms) }
    }

    pub fn hub_next_deadline_ms(now_ms: u32) -> u32 {
        unsafe { hal::hal_hub_next_deadline_ms(now_ms) }
    }

    pub fn hub_online(slot: i32, now_ms: u32) -> bool {
        unsafe { hal::hal_hub_online(slot, now_ms) }
    }

    pub fn hub_take_presence_changes(now_ms: u32) -> u32 {
        unsafe { hal::hal_hub_take_presence_changes(now_ms) }
    }

    pub fn hub_json(buf: &mut [u8], now_ms: u32) -> i32 {
        unsafe { hal::hal_hub_json(buf.as_mut_ptr() as *mut c_char, buf.len(), now_ms) }
    }

    pub fn hub_reset_stats() {
        unsafe { hal::hal_hub_reset_stats() }
    }

    pub fn hub_stalls_json(buf: &mut [u8], now_ms: u32) -> i32 {
        unsafe { hal::hal_hub_stalls_json(buf.as_mut_ptr() as *mut c_char, buf.len(), now_ms) }
    }

    pub fn hub_telemetry_json(buf: &mut [u8], now_ms: u32, since: u32) -> i32 {
        unsafe { hal::hal_hub_telemetry_json(buf.as_mut_ptr() as *mut c_char, buf.len(), now_ms, since) }
    }

    pub fn hub_force_rate(mbps: u8) {
        unsafe { hal::hal_hub_force_rate(mbps) }
    }

    pub fn bench_json(buf: &mut [u8]) -> i32 {
        unsafe { hal::hal_bench_json(buf.as_mut_ptr() as *mut c_char, buf.len()) }
    }

    pub fn hub_reset_stalls() {
        unsafe { hal::hal_hub_reset_stalls() }
    }

    pub fn slot_label(info: &hal::hal_slot_info_t) -> String {
        unsafe { CStr::from_ptr(info.label.as_ptr()) }
            .to_string_lossy()
            .into_owned()
    }
}

#[derive(Clone, Copy)]
struct SlotConfig {
    extra_buttons: u8,
    settle_ms: u16,
    cooldown_ms: u16,
    hotkeys: HotkeyConfig,
}

impl SlotConfig {
    fn to_hal(self) -> hal::hal_config_t {
        let mut out: hal::hal_config_t = zero();
        out.extra_buttons = self.extra_buttons;
        out.settle_ms = self.settle_ms;
        out.cooldown_ms = self.cooldown_ms;
        out.hot_tap = self.hotkeys.tap as u8;
        out.hot_double = self.hotkeys.double_tap as u8;
        out.hot_hold = self.hotkeys.hold as u8;
        out.hot_digits = self.hotkeys.digit_select;
        out.hot_scroll_lock = self.hotkeys.scroll_lock;
        out.hot_pause = self.hotkeys.pause;
        out
    }
}

#[derive(Clone, Copy)]
struct Connection {
    up: bool,
    handle: u16,
    peer_type: u8,
    peer: [u8; 6],
    interval: u16,
    latency: u16,
    timeout: u16,
    mtu: u16,
    encrypted: bool,
    authenticated: bool,
    bonded: bool,
    key_size: u8,
    params_fallback_tried: bool,
}

impl Default for Connection {
    fn default() -> Self {
        Self {
            up: false,
            handle: 0,
            peer_type: 0,
            peer: [0; 6],
            interval: 0,
            latency: 0,
            timeout: 0,
            mtu: 23,
            encrypted: false,
            authenticated: false,
            bonded: false,
            key_size: 0,
            params_fallback_tried: false,
        }
    }
}

#[derive(Clone, Copy)]
struct PendingBind {
    active: bool,
    slot: i32,
    stale_slot: i32,
    binding: hal::hal_receiver_binding_t,
}

impl Default for PendingBind {
    fn default() -> Self {
        Self {
            active: false,
            slot: -1,
            stale_slot: -1,
            binding: zero(),
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum PairIo {
    Auto,
    Keyboard,
    None,
}

#[derive(Clone, Copy, Default)]
struct LatencyStats {
    count: u32,
    sum_us: u64,
    max_us: u32,
    buckets: [u32; 8],
}

impl LatencyStats {
    fn add(&mut self, us: u32) {
        self.count += 1;
        self.sum_us += us as u64;
        self.max_us = self.max_us.max(us);
        let mut i = 0;
        while i < LATENCY_EDGES_US.len() && us >= LATENCY_EDGES_US[i] {
            i += 1;
        }
        self.buckets[i] += 1;
    }
}

#[derive(Clone, Copy)]
struct HistoryEntry {
    kind: ReportKind,
    ingress_us: u32,
    sent_us: u32,
    modifiers: u8,
    keys: [u8; MAX_KEYS],
    buttons: u8,
    x: i16,
    y: i16,
    wheel: i8,
    consumer: u16,
}

impl Default for HistoryEntry {
    fn default() -> Self {
        Self {
            kind: ReportKind::Keyboard,
            ingress_us: 0,
            sent_us: 0,
            modifiers: 0,
            keys: [0; MAX_KEYS],
            buttons: 0,
            x: 0,
            y: 0,
            wheel: 0,
            consumer: 0,
        }
    }
}

fn to_hal_report(report: &OutgoingReport) -> hal::hal_outgoing_report_t {
    let mut out: hal::hal_outgoing_report_t = zero();
    out.kind = report_kind(report.kind);
    out.modifiers = report.keyboard.modifiers;
    out.keys.copy_from_slice(&report.keyboard.keys);
    out.buttons = report.mouse.buttons;
    out.x = report.mouse.x;
    out.y = report.mouse.y;
    out.wheel = report.mouse.wheel;
    out.pan = report.mouse.pan;
    out.consumer = report.consumer;
    out
}

fn flags_to_bools(flags: [u8; 6]) -> [bool; SLOT_COUNT] {
    let mut out = [false; SLOT_COUNT];
    for i in 0..SLOT_COUNT {
        out[i] = flags[i] != 0;
    }
    out
}

fn parse_slot(text: &str) -> i32 {
    match text.parse::<i32>() {
        Ok(slot) if (1..=SLOT_COUNT as i32).contains(&slot) => slot - 1,
        _ => -1,
    }
}

fn parse_mac(text: &str) -> Option<[u8; 6]> {
    let mut out = [0u8; 6];
    let mut count = 0;
    for part in text.split(':') {
        if count >= 6 {
            return None;
        }
        out[count] = u8::from_str_radix(part, 16).ok()?;
        count += 1;
    }
    if count == 6 {
        Some(out)
    } else {
        None
    }
}

fn parse_i32(text: &str) -> i32 {
    // strtol(text, nullptr, 0): optional sign, then 0x hex, leading-0 octal or decimal.
    let text = text.trim();
    let (negative, rest) = if let Some(rest) = text.strip_prefix('-') {
        (true, rest)
    } else if let Some(rest) = text.strip_prefix('+') {
        (false, rest)
    } else {
        (false, text)
    };
    let (radix, digits) = if let Some(rest) = rest
        .strip_prefix("0x")
        .or_else(|| rest.strip_prefix("0X"))
    {
        (16u32, rest)
    } else if rest.len() > 1 && rest.starts_with('0') {
        (8u32, &rest[1..])
    } else {
        (10u32, rest)
    };
    let value = i64::from_str_radix(digits, radix).unwrap_or(0);
    let value = if negative { -value } else { value };
    value.clamp(i32::MIN as i64, i32::MAX as i64) as i32
}

fn char_to_usage(c: char, modifiers: &mut u8, key: &mut u8) -> bool {
    *modifiers = 0;
    match c {
        'a'..='z' => *key = 0x04 + (c as u8 - b'a'),
        'A'..='Z' => {
            *key = 0x04 + (c as u8 - b'A');
            *modifiers = 0x02;
        }
        '1'..='9' => *key = 0x1E + (c as u8 - b'1'),
        '0' => *key = 0x27,
        ' ' => *key = 0x2C,
        '-' => *key = 0x2D,
        '=' => *key = 0x2E,
        ',' => *key = 0x36,
        '.' => *key = 0x37,
        '/' => *key = 0x38,
        ';' => *key = 0x33,
        _ => return false,
    }
    true
}

struct Router {
    link: LinkController,
    pipeline: InputPipeline,
    key_watch: KeyWatch,
    key_repeats: u32,
    scheduler: ReportScheduler,
    config: SlotConfig,
    committed_slot: i32,
    previous_slot: i32,
    pair_io: PairIo,
    conn: Connection,
    usb_sources: [bool; 16],
    usb_keyboards: [bool; 16],
    led_cache: [u8; SLOT_COUNT],
    adv_retry_at_ms: u32,
    adv_retry_pending: bool,
    long_armed: bool,
    pending_bind: PendingBind,
    command_origin: u8,

    event_seq: u32,
    events: VecDeque<(u32, String)>,
    history: VecDeque<HistoryEntry>,
    history_total: u32,
    latency: [LatencyStats; 3],
    usb_inputs: u32,
    usb_transfer_errors: u32,
    notifies: u32,
    notify_no_buffers: u32,
    notify_errors: u32,
    not_subscribed: u32,
    inputs_while_unlinked: u32,
}

impl Router {
    fn new() -> Self {
        let mut usb_sources = [false; 16];
        let mut usb_keyboards = [false; 16];
        usb_sources[0] = false;
        usb_keyboards[0] = false;
        let mut config = SlotConfig {
            extra_buttons: 0,
            settle_ms: 500,
            cooldown_ms: 250,
            hotkeys: HotkeyConfig::default(),
        };
        config.hotkeys = HotkeyConfig::default();
        Self {
            link: LinkController::default(),
            pipeline: InputPipeline::new(),
            key_watch: KeyWatch::default(),
            key_repeats: 0,
            scheduler: ReportScheduler::default(),
            config,
            committed_slot: 0,
            previous_slot: -1,
            pair_io: PairIo::Auto,
            conn: Connection::default(),
            usb_sources,
            usb_keyboards,
            led_cache: [0; SLOT_COUNT],
            adv_retry_at_ms: 0,
            adv_retry_pending: false,
            long_armed: false,
            pending_bind: PendingBind::default(),
            command_origin: ORIGIN_UART,
            event_seq: 1,
            events: VecDeque::new(),
            history: VecDeque::new(),
            history_total: 0,
            latency: [LatencyStats::default(); 3],
            usb_inputs: 0,
            usb_transfer_errors: 0,
            notifies: 0,
            notify_no_buffers: 0,
            notify_errors: 0,
            not_subscribed: 0,
            inputs_while_unlinked: 0,
        }
    }

    fn run(&mut self) -> ! {
        let mut cfg: hal::hal_config_t = zero();
        hw::slots_load_config(&mut cfg);
        self.config = SlotConfig {
            extra_buttons: cfg.extra_buttons,
            settle_ms: cfg.settle_ms,
            cooldown_ms: cfg.cooldown_ms,
            hotkeys: HotkeyConfig {
                tap: hotkey_from_u8(cfg.hot_tap),
                double_tap: hotkey_from_u8(cfg.hot_double),
                hold: hotkey_from_u8(cfg.hot_hold),
                digit_select: cfg.hot_digits,
                scroll_lock: cfg.hot_scroll_lock,
                pause: cfg.hot_pause,
            },
        };
        self.pipeline.set_extra_button_mode(if self.config.extra_buttons == 1 {
            ExtraButtonMode::Mouse
        } else {
            ExtraButtonMode::Consumer
        });
        self.pipeline.set_hotkeys(self.config.hotkeys);
        let mut timing = LinkTiming::default();
        timing.settle_ms = self.config.settle_ms as u32;
        timing.cooldown_ms = self.config.cooldown_ms as u32;
        self.link.set_timing(timing);

        let mut active = hw::slots_load_active_slot();
        if !(0..SLOT_COUNT as i32).contains(&active) {
            active = 0;
        }
        hw::slots_set_active(active);
        self.committed_slot = active;
        self.link.restore(
            active,
            flags_to_bools(hw::slots_paired_flags()),
            flags_to_bools(hw::slots_receiver_flags()),
        );
        let radio_err = hw::hub_begin();
        let reset_reason = unsafe { esp_idf_svc::sys::esp_reset_reason() } as i32;
        self.emit_event(
            "boot",
            &format!(
                ",\"fw\":\"{}\",\"active_slot\":{},\"radio\":{},\"radio_ok\":{},\"reset_reason\":{}",
                fw_version(),
                active + 1,
                hw::hub_radio_up(),
                radio_err == 0,
                reset_reason
            ),
        );
        self.update_indicator();

        loop {
            let now = hw::now_ms();
            let mut wait = self.link.next_deadline_ms(now);
            wait = wait.min(hw::hub_next_deadline_ms(now));
            wait = wait.min(self.pipeline.next_deadline_ms(now));
            if self.scheduler.pending() {
                wait = wait.min(2);
            }
            if self.adv_retry_pending {
                let delta = self.adv_retry_at_ms.wrapping_sub(now) as i32;
                wait = if delta <= 0 { 0 } else { wait.min(delta as u32) };
            }
            let mut event: hal::hal_router_event_t = zero();
            if hw::event_wait(&mut event, wait) {
                self.handle(&event);
                for _ in 0..32 {
                    let mut extra: hal::hal_router_event_t = zero();
                    if !hw::event_wait(&mut extra, 0) {
                        break;
                    }
                    self.handle(&extra);
                }
            }
            if self.adv_retry_pending && (hw::now_ms().wrapping_sub(self.adv_retry_at_ms) as i32) >= 0 {
                self.adv_retry_pending = false;
                self.link.on_advertising_stopped(hw::now_ms());
            }
            let out = self.pipeline.tick(hw::now_ms());
            if out.control.action != ControlAction::None || out.keyboard_changed {
                self.apply_output(out, hw::now_us());
            }
            if let Some((source, event)) = self.key_watch.tick(hw::now_ms()) {
                self.emit_key_event(source, event);
            }
            self.link.tick(hw::now_ms());
            self.drain_actions();
            self.pump();
            self.sync_receivers();
            self.update_indicator();
        }
    }

    fn handle(&mut self, event: &hal::hal_router_event_t) {
        match event.type_ {
            MSG_USB_INPUT => {
                self.usb_inputs += 1;
                let mut input = DecodedInput::default();
                input.has_keyboard = event.has_keyboard;
                input.keyboard_rollover = event.keyboard_rollover;
                input.keyboard.modifiers = event.modifiers;
                input.keyboard.keys.copy_from_slice(&event.keys);
                input.has_mouse = event.has_mouse;
                input.mouse.buttons = event.buttons;
                input.mouse.x = event.x;
                input.mouse.y = event.y;
                input.mouse.wheel = event.wheel;
                input.mouse.pan = event.pan;
                input.has_consumer = event.has_consumer;
                input.consumer = event.consumer;
                self.handle_usb_input(event.source, input, event.t_us);
            }
            MSG_USB_ATTACHED => {
                let source = event.source as usize;
                if source < InputPipeline::MAX_SOURCES {
                    self.usb_sources[source] = true;
                    self.usb_keyboards[source] = event.usb_keyboard;
                }
                self.emit_event(
                    "usb_attached",
                    &format!(
                        ",\"source\":{},\"addr\":{},\"iface\":{},\"vid\":{},\"pid\":{},\"keyboard\":{},\"mouse\":{},\"consumer\":{},\"led\":{},\"boot\":{}",
                        event.source,
                        event.device_address,
                        event.interface,
                        event.vid,
                        event.pid,
                        event.usb_keyboard,
                        event.usb_mouse,
                        event.usb_consumer,
                        event.usb_led_output,
                        event.usb_boot_protocol
                    ),
                );
            }
            MSG_USB_DETACHED => {
                let source = event.source as usize;
                if source < InputPipeline::MAX_SOURCES {
                    self.usb_sources[source] = false;
                    self.usb_keyboards[source] = false;
                }
                if let Some(key_event) = self.key_watch.on_removed(event.source, hw::now_ms()) {
                    self.emit_key_event(event.source, key_event);
                }
                let out = self.pipeline.on_source_removed(event.source);
                self.apply_output(out, event.t_us);
                self.emit_event("usb_detached", &format!(",\"source\":{}", event.source));
            }
            MSG_USB_ERROR => {
                self.usb_transfer_errors += 1;
                // The driver does not restart the interface: whatever it held
                // stays held until it is replugged.
                self.emit_event("usb_error", &format!(",\"source\":{}", event.source));
            }
            MSG_BLE => self.handle_ble(event),
            MSG_BUTTON => self.handle_button(event.button),
            MSG_RADIO_RX => self.handle_radio_rx(event),
            MSG_RADIO_SENT => {
                hw::hub_on_radio_sent(&event.radio_mac, event.delivered, hw::now_ms(), event.t_us);
                hw::hub_pump(hw::now_ms());
            }
            MSG_RECEIVER_ATTACHED => self.handle_receiver_attached(event),
            MSG_RECEIVER_BIND_RESULT => self.handle_receiver_bound(event),
            MSG_COMMAND => {
                let line = unsafe { CStr::from_ptr(event.text.as_ptr()) }
                    .to_string_lossy()
                    .into_owned();
                self.command_origin = event.source;
                self.handle_command(&line);
                self.command_origin = ORIGIN_UART;
            }
            _ => {}
        }
        self.drain_actions();
    }

    fn handle_usb_input(&mut self, source: u8, input: DecodedInput, t_us: u32) {
        let out = self.pipeline.on_input(source, &input, hw::now_ms());
        self.apply_output(out, t_us);
        if input.has_keyboard && !input.keyboard_rollover {
            if let Some(event) = self.key_watch.on_report(source, &input.keyboard, hw::now_ms()) {
                self.emit_key_event(source, event);
            }
        }
    }

    /// Never says which key: these events are meant to be logged.
    fn emit_key_event(&mut self, source: u8, event: KeyEvent) {
        let (name, fields) = match event {
            KeyEvent::Repeat { gap_ms } => {
                self.key_repeats += 1;
                ("key_repeat", format!(",\"gap_ms\":{}", gap_ms))
            }
            KeyEvent::LongHold { ms } => ("key_long_hold", format!(",\"ms\":{}", ms)),
            KeyEvent::LongHoldEnd { ms } => ("key_long_hold_end", format!(",\"ms\":{}", ms)),
            KeyEvent::HeldAtUnplug { keys, ms, quiet_ms } => (
                "key_held_at_unplug",
                format!(",\"keys\":{},\"ms\":{},\"quiet_ms\":{}", keys, ms, quiet_ms),
            ),
        };
        self.emit_event(name, &format!(",\"source\":{}{}", source, fields));
    }

    fn apply_output(&mut self, out: PipelineOutput, t_us: u32) {
        let now = hw::now_ms();
        match out.control.action {
            ControlAction::NextSlot => {
                self.link.request_next(true, now);
                let target = self.link.snapshot(now).ui_slot + 1;
                self.emit_event("control", &format!(",\"action\":\"next\",\"target\":{}", target));
            }
            ControlAction::SelectSlot => {
                self.link.request_select(out.control.slot, false, now);
                self.emit_event(
                    "control",
                    &format!(",\"action\":\"select\",\"target\":{}", out.control.slot + 1),
                );
            }
            ControlAction::PreviousSlot => {
                let target = if self.previous_slot >= 0 && self.previous_slot != self.committed_slot {
                    self.previous_slot
                } else {
                    -1
                };
                if target >= 0 {
                    self.link.request_select(target, false, now);
                } else {
                    self.link.request_next(true, now);
                }
                let shown = if target >= 0 {
                    target + 1
                } else {
                    self.link.snapshot(now).ui_slot + 1
                };
                self.emit_event(
                    "control",
                    &format!(",\"action\":\"previous\",\"target\":{}", shown),
                );
            }
            ControlAction::PairOrClear => self.pair_or_clear("hotkey"),
            ControlAction::HotkeysOff => self.emit_event(
                "hotkeys",
                &format!(",\"enabled\":false,\"seconds\":{}", InputPipeline::BYPASS_MS / 1000),
            ),
            ControlAction::HotkeysOn => self.emit_event("hotkeys", ",\"enabled\":true"),
            ControlAction::None => {}
        }

        match out.passkey.action {
            PasskeyAction::Edited => self.emit_event(
                "passkey_typing",
                &format!(",\"digits\":{}", out.passkey.digits),
            ),
            PasskeyAction::Submit => {
                let err = if self.conn.up {
                    hw::ble_inject_passkey(self.conn.handle, out.passkey.value)
                } else {
                    -1
                };
                self.emit_event(
                    "passkey_submitted",
                    &format!(",\"source\":\"keyboard\",\"ok\":{}", err == 0),
                );
            }
            PasskeyAction::Cancel => {
                self.link.request_cancel_pairing(now);
                self.emit_event("pairing_cancelled", ",\"by\":\"escape\"");
            }
            PasskeyAction::None => {}
        }

        if out.keyboard_changed || out.mouse_changed || out.consumer_changed {
            hw::hub_note_activity(now);
        }
        if self.link.snapshot(now).active_receiver {
            let mut o: hal::hal_pipeline_output_t = zero();
            o.keyboard_changed = out.keyboard_changed;
            o.modifiers = out.keyboard.modifiers;
            o.keys.copy_from_slice(&out.keyboard.keys);
            o.mouse_changed = out.mouse_changed;
            o.buttons = out.mouse.buttons;
            o.x = out.mouse.x;
            o.y = out.mouse.y;
            o.wheel = out.mouse.wheel;
            o.pan = out.mouse.pan;
            o.consumer_changed = out.consumer_changed;
            o.consumer = out.consumer;
            hw::hub_apply(&o, t_us);
            hw::hub_pump(now);
            return;
        }
        if !self.forwarding() {
            if out.keyboard_changed || out.mouse_changed || out.consumer_changed {
                self.inputs_while_unlinked += 1;
            }
            return;
        }
        if out.keyboard_changed {
            self.scheduler.push_keyboard(out.keyboard, t_us);
        }
        if out.consumer_changed {
            self.scheduler.push_consumer(out.consumer, t_us);
        }
        if out.mouse_changed {
            self.scheduler.push_mouse(out.mouse, t_us);
        }
    }

    fn pair_or_clear(&mut self, via: &str) {
        let now = hw::now_ms();
        let snap = self.link.snapshot(now);
        let slot = snap.ui_slot;
        if slot != snap.active_slot {
            self.link.request_select(slot, false, now);
        }
        let occupied = self.link.slot_occupied(slot);
        if occupied {
            self.link.request_clear(slot, now);
        } else {
            self.link.request_pair(now);
        }
        if via == "button" {
            self.emit_event(
                "button",
                &format!(",\"gesture\":\"long\",\"action\":\"{}\",\"slot\":{}", if occupied { "clear" } else { "pair" }, slot + 1),
            );
        } else {
            self.emit_event(
                "control",
                &format!(",\"action\":\"{}\",\"slot\":{}", if occupied { "clear" } else { "pair" }, slot + 1),
            );
        }
    }

    fn handle_button(&mut self, button: u8) {
        let now = hw::now_ms();
        match button {
            BUTTON_SHORT => {
                self.link.request_next(true, now);
                let target = self.link.snapshot(now).ui_slot + 1;
                self.emit_event(
                    "button",
                    &format!(",\"gesture\":\"short\",\"target\":{}", target),
                );
            }
            BUTTON_LONG_ARMED => {
                self.long_armed = true;
                self.emit_event("button", ",\"gesture\":\"long_armed\"");
            }
            BUTTON_LONG => {
                self.long_armed = false;
                self.pair_or_clear("button");
            }
            _ => {}
        }
    }

    fn handle_ble(&mut self, e: &hal::hal_router_event_t) {
        let now = hw::now_ms();
        match e.ble_type {
            BLE_STACK_READY => {
                self.link.on_stack_ready(now);
                self.emit_event("ble_ready", "");
            }
            BLE_STACK_RESET => {
                self.conn = Connection::default();
                self.link.on_stack_reset(now);
                self.emit_event("ble_reset", &format!(",\"reason\":{}", e.status));
            }
            BLE_ADVERTISING_STOPPED => self.link.on_advertising_stopped(now),
            BLE_CONNECTED => {
                self.conn = Connection::default();
                self.conn.up = true;
                self.conn.handle = e.conn_handle;
                self.conn.peer_type = e.peer_type;
                self.conn.peer.copy_from_slice(&e.peer);
                self.conn.interval = e.interval;
                self.conn.latency = e.latency;
                self.conn.timeout = e.timeout;
                self.scheduler.reset(hw::now_us());
                self.scheduler.set_interval_us(e.interval as u32 * 1250);
                self.link.on_connected(e.conn_handle, now);
                let snap = self.link.snapshot(now);
                let mut peer = [0u8; 6];
                peer.copy_from_slice(&e.peer);
                self.emit_event(
                    "connected",
                    &format!(
                        ",\"slot\":{},\"handle\":{},\"peer\":\"{}\",\"peer_type\":{},\"pairing\":{},\"interval_us\":{}",
                        snap.conn_slot + 1,
                        e.conn_handle,
                        mac_str(&peer),
                        e.peer_type,
                        snap.conn_pairing_session,
                        e.interval as u32 * 1250
                    ),
                );
            }
            BLE_DISCONNECTED => {
                let before = self.link.snapshot(now);
                let was_ours = self.conn.up && self.conn.handle == e.conn_handle;
                if was_ours {
                    self.conn = Connection::default();
                }
                hw::ble_clear_subscriptions();
                self.scheduler.reset(hw::now_us());
                self.link.on_disconnected(e.conn_handle, now);
                self.emit_event(
                    "disconnected",
                    &format!(
                        ",\"slot\":{},\"reason\":{},\"hci\":{},\"drop\":\"{}\"",
                        before.conn_slot + 1,
                        e.status,
                        hci_code(e.status),
                        drop_reason_name(before.last_drop)
                    ),
                );
            }
            BLE_ENCRYPTION_CHANGED => {
                let ok = e.status == 0 && e.flag_a;
                if self.conn.up && self.conn.handle == e.conn_handle {
                    self.conn.encrypted = ok;
                    self.conn.authenticated = e.flag_b;
                    self.conn.bonded = e.flag_c;
                    self.conn.key_size = e.key_size;
                }
                let slot = self.link.snapshot(now).conn_slot;
                if ok && slot >= 0 {
                    let mut info: hal::hal_slot_info_t = zero();
                    hw::slots_info(slot, &mut info);
                    if info.paired && info.gatt_version != GATT_LAYOUT_VERSION {
                        hw::ble_indicate_service_changed();
                        hw::slots_set_gatt_version(slot, GATT_LAYOUT_VERSION);
                        self.emit_event(
                            "service_changed",
                            &format!(",\"slot\":{},\"from\":{}", slot + 1, info.gatt_version),
                        );
                    }
                }
                self.link.on_encryption(e.conn_handle, ok, now);
                self.emit_event(
                    "encryption",
                    &format!(
                        ",\"slot\":{},\"ok\":{},\"status\":{},\"hci\":{},\"authenticated\":{},\"bonded\":{},\"key_size\":{}",
                        slot + 1,
                        ok,
                        e.status,
                        hci_code(e.status),
                        e.flag_b,
                        e.flag_c,
                        e.key_size
                    ),
                );
                if !ok && e.status != 0 {
                    let hci = hci_code(e.status);
                    if hci == 0x06 || hci == 0x3D || hci == 0x05 {
                        hw::indicator_flash_error();
                        self.emit_event(
                            "host_bond_mismatch",
                            &format!(",\"slot\":{},\"hci\":{},\"hint\":\"clear the slot and pair again; remove the old entry on the host\"", slot + 1, hci),
                        );
                    }
                }
            }
            BLE_PASSKEY_REQUESTED => {
                self.link.on_passkey_requested(e.conn_handle, now);
                self.emit_event(
                    "passkey_requested",
                    &format!(
                        ",\"slot\":{},\"handle\":{}",
                        self.link.snapshot(now).conn_slot + 1,
                        e.conn_handle
                    ),
                );
            }
            BLE_PASSKEY_DISPLAYED => {
                self.emit_event("passkey_display", &format!(",\"passkey\":{}", e.value))
            }
            BLE_NUMERIC_COMPARISON => self.emit_event(
                "numeric_comparison_rejected",
                &format!(",\"value\":{}", e.value),
            ),
            BLE_PAIRING_COMPLETE => {
                let slot = self.link.snapshot(now).conn_slot;
                let mut info: hal::hal_slot_info_t = zero();
                if slot >= 0 {
                    hw::slots_info(slot, &mut info);
                }
                if e.status != 0 {
                    self.link.on_pairing_failed(e.conn_handle, now);
                    hw::indicator_flash_error();
                    self.emit_event(
                        "pairing_failed",
                        &format!(",\"slot\":{},\"status\":{},\"reason\":\"smp_error\"", slot + 1, e.status),
                    );
                } else {
                    self.emit_event(
                        "pairing_complete",
                        &format!(
                            ",\"slot\":{},\"authenticated\":{},\"bond_stored\":{}",
                            slot + 1,
                            self.conn.authenticated,
                            info.paired
                        ),
                    );
                }
            }
            BLE_BOND_STORED => {
                hw::slots_set_gatt_version(e.ble_slot, GATT_LAYOUT_VERSION);
                self.link.on_bond_stored(e.ble_slot, now);
                let mut info: hal::hal_slot_info_t = zero();
                hw::slots_info(e.ble_slot, &mut info);
                let mut peer = [0u8; 6];
                peer.copy_from_slice(&info.peer);
                self.emit_event(
                    "bond_stored",
                    &format!(
                        ",\"slot\":{},\"peer\":\"{}\",\"authenticated\":{},\"sc\":{}",
                        e.ble_slot + 1,
                        mac_str(&peer),
                        info.authenticated,
                        info.secure_connections
                    ),
                );
            }
            BLE_BOND_DELETED => {
                self.link.set_slot_paired(e.ble_slot, false);
                self.emit_event("bond_deleted", &format!(",\"slot\":{}", e.ble_slot + 1));
            }
            BLE_BOND_REJECTED => {
                if self.conn.up {
                    self.link.on_pairing_failed(self.conn.handle, now);
                }
                hw::indicator_flash_error();
                self.emit_event(
                    "bond_rejected",
                    &format!(",\"slot\":{},\"hint\":\"slot is occupied or not in pairing mode\"", e.ble_slot + 1),
                );
            }
            BLE_REPEAT_PAIRING => {
                self.emit_event("repeat_pairing", &format!(",\"allowed\":{}", e.flag_a))
            }
            BLE_SUBSCRIBE => self.emit_event(
                "subscribe",
                &format!(",\"attr\":{},\"notify\":{},\"reason\":{}", e.value, e.flag_a, e.status),
            ),
            BLE_CONN_PARAMS_UPDATED => {
                if self.conn.up && self.conn.handle == e.conn_handle && e.status == 0 {
                    self.conn.interval = e.interval;
                    self.conn.latency = e.latency;
                    self.conn.timeout = e.timeout;
                    self.scheduler.set_interval_us(e.interval as u32 * 1250);
                } else if self.conn.up && e.status != 0 && !self.conn.params_fallback_tried {
                    self.conn.params_fallback_tried = true;
                    hw::ble_request_conn_params(self.conn.handle, true);
                }
                self.emit_event(
                    "conn_params",
                    &format!(
                        ",\"status\":{},\"interval_us\":{},\"latency\":{},\"timeout_ms\":{}",
                        e.status,
                        self.conn.interval as u32 * 1250,
                        self.conn.latency,
                        self.conn.timeout as u32 * 10
                    ),
                );
            }
            BLE_LED_OUTPUT => {
                let slot = self.link.snapshot(now).conn_slot;
                if slot >= 0 {
                    self.led_cache[slot as usize] = e.value as u8;
                }
                hw::usb_set_leds(e.value as u8);
                self.emit_event(
                    "led_output",
                    &format!(",\"slot\":{},\"leds\":{}", slot + 1, e.value),
                );
            }
            BLE_PROTOCOL_MODE => {
                self.scheduler.set_mouse_limit(if e.value == 0 { 127 } else { 32767 });
                self.emit_event(
                    "protocol_mode",
                    &format!(",\"mode\":\"{}\"", if e.value == 0 { "boot" } else { "report" }),
                );
            }
            BLE_MTU => self.conn.mtu = e.value as u16,
            _ => {}
        }
    }

    fn drain_actions(&mut self) {
        while let Some(action) = self.link.poll_action() {
            self.execute(action);
        }
    }

    fn send_now(&mut self, report: &OutgoingReport) {
        let hal_report = to_hal_report(report);
        if hw::ble_send(self.conn.handle, &hal_report) == SEND_SENT {
            self.notifies += 1;
        }
    }

    fn execute(&mut self, action: LinkAction) {
        let now = hw::now_ms();
        match action.typ {
            LinkActionType::ApplyIdentity => {
                hw::slots_set_active(action.slot);
                let mut info: hal::hal_slot_info_t = zero();
                hw::slots_info(action.slot, &mut info);
                let name = hw::slots_name(action.slot);
                let name_c = CString::new(name).unwrap_or_default();
                let err = hw::ble_apply_identity(&info.address, &name_c);
                hw::usb_set_leds(self.led_cache[action.slot as usize]);
                let address = info.address;
                self.emit_event(
                    "identity",
                    &format!(
                        ",\"slot\":{},\"name\":\"{}\",\"address\":\"{}\",\"ok\":{}",
                        action.slot + 1,
                        json_escape(&hw::slots_name(action.slot)),
                        mac_str(&address),
                        err == 0
                    ),
                );
            }
            LinkActionType::StartAdvertising => {
                let mut keyboard_io = false;
                if action.pairing {
                    keyboard_io = self.pair_io == PairIo::Keyboard
                        || (self.pair_io == PairIo::Auto && self.keyboards_attached() > 0);
                    hw::ble_configure_pairing(keyboard_io);
                }
                let err = hw::ble_start_advertising(action.pairing, action.fast);
                let mut fields = format!(
                    ",\"slot\":{},\"pairing\":{},\"fast\":{}",
                    action.slot + 1,
                    action.pairing,
                    action.fast
                );
                if action.pairing {
                    fields.push_str(&format!(
                        ",\"io\":\"{}\"",
                        if keyboard_io { "keyboard" } else { "none" }
                    ));
                }
                fields.push_str(&format!(",\"ok\":{}", err == 0));
                self.emit_event("advertising", &fields);
                if err != 0 {
                    self.adv_retry_pending = true;
                    self.adv_retry_at_ms = now.wrapping_add(500);
                }
            }
            LinkActionType::StopAdvertising => hw::ble_stop_advertising(),
            LinkActionType::ReleaseInputs => {
                let _ = self.pipeline.mask_held_inputs();
                self.scheduler.reset(hw::now_us());
                if self.conn.up && self.conn.encrypted {
                    let mut report = OutgoingReport::default();
                    report.kind = ReportKind::Keyboard;
                    self.send_now(&report);
                    report.kind = ReportKind::Mouse;
                    self.send_now(&report);
                    report.kind = ReportKind::Consumer;
                    self.send_now(&report);
                }
                let reason = drop_reason_name(self.link.snapshot(now).last_drop);
                self.emit_event(
                    "releasing",
                    &format!(",\"slot\":{},\"reason\":\"{}\"", action.slot + 1, reason),
                );
            }
            LinkActionType::Terminate => {
                hw::ble_terminate(action.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
            LinkActionType::ClearSlot => {
                hw::hub_unbind(action.slot);
                if self.pending_bind.active && self.pending_bind.slot == action.slot {
                    self.pending_bind.active = false;
                }
                hw::slots_clear(action.slot);
                self.led_cache[action.slot as usize] = 0;
                let mut info: hal::hal_slot_info_t = zero();
                hw::slots_info(action.slot, &mut info);
                let address = info.address;
                self.emit_event(
                    "slot_cleared",
                    &format!(
                        ",\"slot\":{},\"new_address\":\"{}\",\"generation\":{}",
                        action.slot + 1,
                        mac_str(&address),
                        info.generation
                    ),
                );
            }
            LinkActionType::MaskInputs => {
                let _ = self.pipeline.mask_held_inputs();
                self.scheduler.reset(hw::now_us());
            }
            LinkActionType::PersistActiveSlot => {
                hw::slots_save_active_slot(action.slot);
                if action.slot != self.committed_slot {
                    self.previous_slot = self.committed_slot;
                    self.committed_slot = action.slot;
                }
                self.emit_event(
                    "slot_selected",
                    &format!(
                        ",\"slot\":{},\"paired\":{},\"receiver\":{}",
                        action.slot + 1,
                        self.link.slot_paired(action.slot),
                        self.link.slot_receiver(action.slot)
                    ),
                );
            }
            LinkActionType::PairingWindow => {
                hw::slots_set_pairing_window(action.slot);
                if action.slot >= 0 {
                    self.emit_event(
                        "pairing_window_open",
                        &format!(
                            ",\"slot\":{},\"seconds\":{}",
                            action.slot + 1,
                            self.link.timing().pairing_window_ms / 1000
                        ),
                    );
                } else {
                    self.emit_event("pairing_window_closed", "");
                }
            }
            LinkActionType::PasskeyCapture => {
                self.pipeline.set_passkey_capture(action.enabled);
                self.emit_event(
                    "passkey_capture",
                    &format!(",\"enabled\":{}", action.enabled),
                );
            }
            LinkActionType::RequestConnParams => {
                if self.conn.up {
                    hw::ble_request_conn_params(self.conn.handle, false);
                }
            }
        }
    }

    fn pump(&mut self) {
        if !self.forwarding() {
            return;
        }
        let t = hw::now_us();
        while let Some(report) = self.scheduler.pop(t) {
            let hal_report = to_hal_report(&report);
            let result = hw::ble_send(self.conn.handle, &hal_report);
            match result {
                SEND_NO_BUFFERS => {
                    self.scheduler.unpop(&report);
                    self.notify_no_buffers += 1;
                    return;
                }
                SEND_NOT_SUBSCRIBED => {
                    self.not_subscribed += 1;
                    continue;
                }
                SEND_ERROR => {
                    self.notify_errors += 1;
                    continue;
                }
                _ => {}
            }
            self.notifies += 1;
            let sent = hw::now_us();
            self.latency[report_kind(report.kind) as usize].add(sent.wrapping_sub(report.ingress_us));
            let mut entry = HistoryEntry::default();
            entry.kind = report.kind;
            entry.ingress_us = report.ingress_us;
            entry.sent_us = sent;
            entry.modifiers = report.keyboard.modifiers;
            entry.keys = report.keyboard.keys;
            entry.buttons = report.mouse.buttons;
            entry.x = report.mouse.x as i16;
            entry.y = report.mouse.y as i16;
            entry.wheel = report.mouse.wheel as i8;
            entry.consumer = report.consumer;
            self.history.push_back(entry);
            if self.history.len() > HISTORY_DEPTH {
                self.history.pop_front();
            }
            self.history_total += 1;
        }
    }

    fn update_indicator(&self) {
        let snap = self.link.snapshot(hw::now_ms());
        let mode = if snap.phase == LinkPhase::StackDown {
            IND_OFF
        } else if self.pipeline.passkey_capture() {
            IND_PASSKEY
        } else if snap.ui_slot != snap.active_slot
            || snap.phase == LinkPhase::Releasing
            || snap.phase == LinkPhase::Disconnecting
            || snap.phase == LinkPhase::Cooldown
        {
            IND_SWITCHING
        } else if snap.active_receiver {
            if hw::hub_online(snap.active_slot, hw::now_ms()) {
                IND_CONNECTED
            } else {
                IND_ADVERTISING
            }
        } else if snap.phase == LinkPhase::Connected {
            if snap.conn_encrypted {
                IND_CONNECTED
            } else if snap.conn_pairing_session {
                IND_PAIRING
            } else {
                IND_ADVERTISING
            }
        } else if snap.phase == LinkPhase::Advertising {
            if snap.adv_pairing {
                IND_PAIRING
            } else {
                IND_ADVERTISING
            }
        } else if self.link.slot_occupied(snap.active_slot) {
            IND_ADVERTISING
        } else {
            IND_IDLE_UNPAIRED
        };
        hw::indicator_set_view(mode, snap.ui_slot);
    }

    fn sync_receivers(&mut self) {
        let now = hw::now_ms();
        let snap = self.link.snapshot(now);
        let want = if snap.active_receiver { snap.active_slot } else { -1 };
        if want != hw::hub_selected() {
            hw::hub_select(want);
            if want >= 0 {
                hw::usb_set_leds(self.led_cache[want as usize]);
            }
        }
        hw::hub_pump(now);
        let changed = hw::hub_take_presence_changes(now);
        for slot in 0..SLOT_COUNT {
            if changed & (1u32 << slot) != 0 {
                let online = hw::hub_online(slot as i32, now);
                self.emit_event(
                    if online { "receiver_online" } else { "receiver_offline" },
                    &format!(",\"slot\":{}", slot + 1),
                );
            }
        }
    }

    fn handle_radio_rx(&mut self, event: &hal::hal_router_event_t) {
        let len = (event.length as usize).min(60usize);
        let result = hw::hub_on_radio_rx(
            &event.radio_mac,
            event.rssi,
            &event.frame[..len],
            hw::now_ms(),
        );
        let slot = result.slot;
        if slot < 0 || !result.leds_changed {
            return;
        }
        self.led_cache[slot as usize] = result.leds;
        if slot == hw::hub_selected() {
            hw::usb_set_leds(result.leds);
        }
        self.emit_event(
            "led_output",
            &format!(",\"slot\":{},\"leds\":{},\"via\":\"receiver\"", slot + 1, result.leds),
        );
    }

    fn new_binding(
        &mut self,
        slot: i32,
        mac: &[u8; 6],
    ) -> Option<(hal::hal_receiver_binding_t, hal::hal_bind_request_t)> {
        if hw::hub_ensure_radio() != 0 || hw::hub_epoch() == 0 {
            return None;
        }
        let mut binding: hal::hal_receiver_binding_t = zero();
        binding.present = true;
        binding.mac.copy_from_slice(mac);
        hw::random_bytes(&mut binding.key);
        binding.channel = 1;
        binding.tx_level = 1;
        let mut request: hal::hal_bind_request_t = zero();
        hw::hub_router_mac(&mut request.router_mac);
        request.channel = binding.channel;
        request.slot = slot as u8;
        request.key.copy_from_slice(&binding.key);
        request.router_epoch = hw::hub_epoch();
        Some((binding, request))
    }

    fn finish_binding(&mut self, slot: i32, binding: &hal::hal_receiver_binding_t) {
        let now = hw::now_ms();
        if self.link.snapshot(now).pairing_slot == slot {
            self.link.request_cancel_pairing(now);
        }
        hw::hub_bind(slot, binding);
        self.link.set_slot_receiver(slot, true);
        self.drain_actions();
    }

    fn handle_receiver_attached(&mut self, event: &hal::hal_router_event_t) {
        let now = hw::now_ms();
        let identity = &event.identity;
        // One event with the identity and the outcome, matching receiver.cpp.
        let mut fields = format!(
            ",\"source\":{},\"identity\":{},\"mac\":\"{}\",\"bound\":{}",
            event.source,
            event.identity_ok,
            mac_str(&identity.mac),
            identity.bound
        );
        if !event.identity_ok {
            hw::indicator_flash_error();
            fields.push_str(",\"result\":\"unreadable\",\"hint\":\"flash the receiver firmware that matches this router\"");
            self.emit_event("receiver_attached", &fields);
            return;
        }
        let mut our_mac = [0u8; 6];
        hw::hub_router_mac(&mut our_mac);
        let known = hw::hub_slot_of(&identity.mac);
        if known >= 0
            && identity.bound
            && identity.slot as i32 == known
            && identity.router_mac == our_mac
        {
            fields.push_str(&format!(",\"result\":\"already_bound\",\"slot\":{}", known + 1));
            self.emit_event("receiver_attached", &fields);
            return;
        }
        let slot = self.link.snapshot(now).active_slot;
        if self.link.slot_occupied(slot) && slot != known {
            hw::indicator_flash_error();
            fields.push_str(&format!(
                ",\"result\":\"refused\",\"slot\":{},\"hint\":\"select an empty slot (or clear this one), then plug the receiver in again\"",
                slot + 1
            ));
            self.emit_event("receiver_attached", &fields);
            return;
        }
        if self.pending_bind.active {
            fields.push_str(",\"result\":\"busy\"");
            self.emit_event("receiver_attached", &fields);
            return;
        }
        let Some((binding, mut request)) = self.new_binding(slot, &identity.mac) else {
            hw::indicator_flash_error();
            fields.push_str(",\"result\":\"radio_unavailable\"");
            self.emit_event("receiver_attached", &fields);
            return;
        };
        let err = hw::usb_bind_receiver(event.source, &request);
        wipe(&mut request.key);
        if err != 0 {
            hw::indicator_flash_error();
            fields.push_str(",\"result\":\"bind_not_started\"");
            self.emit_event("receiver_attached", &fields);
            return;
        }
        self.pending_bind = PendingBind {
            active: true,
            slot,
            stale_slot: if known >= 0 && known != slot { known } else { -1 },
            binding,
        };
        fields.push_str(&format!(",\"result\":\"binding\",\"slot\":{}", slot + 1));
        self.emit_event("receiver_attached", &fields);
    }

    fn handle_receiver_bound(&mut self, event: &hal::hal_router_event_t) {
        let mut pending = self.pending_bind;
        self.pending_bind = PendingBind::default();
        if !pending.active || event.bind_slot != pending.slot {
            return;
        }
        let mut ok = event.bind_ok && event.identity.mac == pending.binding.mac;
        if ok && pending.stale_slot >= 0 {
            hw::hub_unbind(pending.stale_slot);
            self.link.request_clear(pending.stale_slot, hw::now_ms());
            self.drain_actions();
        }
        let err = if ok {
            hw::slots_set_receiver(pending.slot, &pending.binding)
        } else {
            -1
        };
        ok = ok && err == 0;
        if ok {
            self.finish_binding(pending.slot, &pending.binding);
        } else {
            hw::indicator_flash_error();
        }
        let mut fields = format!(
            ",\"slot\":{},\"mac\":\"{}\"",
            pending.slot + 1,
            mac_str(&pending.binding.mac)
        );
        if !ok {
            fields.push_str(&format!(
                ",\"reason\":\"{}\"",
                if !event.bind_ok { "receiver_did_not_confirm" } else { "store_failed" }
            ));
        } else if pending.stale_slot >= 0 {
            fields.push_str(&format!(",\"moved_from\":{}", pending.stale_slot + 1));
        }
        self.emit_event(
            if ok { "receiver_bound" } else { "receiver_bind_failed" },
            &fields,
        );
        wipe(&mut pending.binding.key);
    }

    fn keyboards_attached(&self) -> i32 {
        self.usb_keyboards.iter().filter(|&&k| k).count() as i32
    }

    fn forwarding(&self) -> bool {
        self.conn.up && self.conn.encrypted && !self.pipeline.passkey_capture()
    }

    fn emit_event(&mut self, name: &str, fields: &str) {
        let line = format!(
            "{{\"evt\":\"{}\",\"seq\":{},\"t\":{}{}}}",
            name,
            self.event_seq,
            hw::now_ms(),
            fields
        );
        self.event_seq += 1;
        self.events.push_back((self.event_seq - 1, line.clone()));
        if self.events.len() > EVENT_RING {
            self.events.pop_front();
        }
        self.console_line(&format!("@{}", line));
    }

    fn console_line(&self, line: &str) {
        if let Ok(c) = CString::new(line) {
            hw::console_write_line(&c);
        }
    }

    fn write_reply(&self, line: &str) {
        if let Ok(c) = CString::new(line) {
            hw::console_write_line(&c);
            if self.command_origin == ORIGIN_BLE {
                hw::ble_serial_write_line(&c);
            }
        }
    }

    fn reply_ok(&self, id: u32, result: &str) {
        let result = if result.is_empty() { "{}" } else { result };
        self.write_reply(&format!("@{{\"id\":{},\"ok\":true,\"result\":{}}}", id, result));
    }

    fn reply_error(&self, id: u32, error: &str) {
        self.write_reply(&format!(
            "@{{\"id\":{},\"ok\":false,\"error\":\"{}\"}}",
            id,
            json_escape(error)
        ));
    }

    fn hello_json(&self) -> String {
        format!(
            "{{\"role\":\"router\",\"fw\":\"{}\",\"build\":\"rust\",\"uptime_ms\":{},\"protocol\":1}}",
            fw_version(),
            hw::now_ms()
        )
    }

    fn state_json(&self) -> Option<String> {
        let now = hw::now_ms();
        let s = self.link.snapshot(now);
        let mut buf = [0u8; 4096];
        let mut w = JsonWriter::new(&mut buf);
        w.begin_object();
        w.kv("fw", fw_version()).kv_u("uptime_ms", now as u64);
        w.key("link").begin_object();
        w.kv("phase", link_phase_name(s.phase));
        w.kv_i("active_slot", s.active_slot as i64 + 1);
        w.kv_i("ui_slot", s.ui_slot as i64 + 1);
        w.kv_i("adv_slot", s.adv_slot as i64 + 1);
        w.kv_bool("adv_pairing", s.adv_pairing);
        w.kv_bool("adv_fast", s.adv_fast);
        w.kv_i("pairing_slot", s.pairing_slot as i64 + 1);
        w.kv_u("pairing_remaining_ms", s.pairing_remaining_ms as u64);
        w.kv("last_drop", drop_reason_name(s.last_drop));
        w.kv_bool("active_receiver", s.active_receiver);
        w.kv(
            "pair_io",
            match self.pair_io {
                PairIo::Auto => "auto",
                PairIo::Keyboard => "keyboard",
                PairIo::None => "none",
            },
        );
        w.end_object();
        w.key("conn").begin_object();
        w.kv_bool("up", self.conn.up);
        if self.conn.up {
            w.kv_i("slot", s.conn_slot as i64 + 1);
            w.kv_u("handle", self.conn.handle as u64);
            w.key("peer").address(&self.conn.peer);
            w.kv_u("peer_type", self.conn.peer_type as u64);
            w.kv_bool("encrypted", self.conn.encrypted);
            w.kv_bool("authenticated", self.conn.authenticated);
            w.kv_bool("bonded", self.conn.bonded);
            w.kv_u("key_size", self.conn.key_size as u64);
            w.kv_u("interval_us", self.conn.interval as u64 * 1250);
            w.kv_u("latency", self.conn.latency as u64);
            w.kv_u("timeout_ms", self.conn.timeout as u64 * 10);
            w.kv_u("mtu", self.conn.mtu as u64);
            w.kv("protocol", if hw::ble_boot_protocol() { "boot" } else { "report" });
            w.key("subscribed").begin_object();
            w.kv_bool("keyboard", hw::ble_subscribed(0));
            w.kv_bool("mouse", hw::ble_subscribed(1));
            w.kv_bool("consumer", hw::ble_subscribed(2));
            w.end_object();
        }
        w.end_object();
        w.key("slots").begin_array();
        for slot in 0..SLOT_COUNT as i32 {
            let mut info: hal::hal_slot_info_t = zero();
            hw::slots_info(slot, &mut info);
            let label = hw::slot_label(&info);
            w.begin_object();
            w.kv_i("slot", slot as i64 + 1);
            w.kv("name", &hw::slots_name(slot));
            w.kv("color", &hw::slots_color_name(slot));
            w.kv("label", &label);
            w.key("address").address(&info.address);
            w.kv_bool("paired", info.paired);
            w.kv_u("generation", info.generation as u64);
            if info.paired {
                w.key("peer").address(&info.peer);
                w.kv_u("peer_type", info.peer_type as u64);
                w.kv_bool("authenticated", info.authenticated);
                w.kv_bool("sc", info.secure_connections);
                w.kv_u("cccds", info.cccd_count as u64);
                w.kv_u("gatt_version", info.gatt_version as u64);
            }
            if info.receiver {
                w.kv_bool("receiver", true);
                w.key("receiver_mac").mac(&info.receiver_mac);
                w.kv("receiver_power", tx_level_name(info.receiver_tx_level));
                w.kv_bool("receiver_online", hw::hub_online(slot, now));
            }
            w.kv_u("leds", self.led_cache[slot as usize] as u64);
            w.end_object();
        }
        w.end_array();
        w.key("input").begin_object();
        w.kv_bool("passkey_capture", self.pipeline.passkey_capture());
        w.kv_u("passkey_digits", self.pipeline.passkey_digits() as u64);
        w.kv_u("hotkeys_off_ms", self.pipeline.bypass_remaining_ms(now) as u64);
        w.kv_i("previous_slot", self.previous_slot as i64 + 1);
        let kb = self.pipeline.forwarded_keyboard();
        w.key("keyboard").begin_object();
        w.kv_u("modifiers", kb.modifiers as u64);
        w.key("keys").begin_array();
        for &key in kb.keys.iter() {
            if key != 0 {
                w.unum(key as u64);
            }
        }
        w.end_array().end_object();
        w.kv_u("buttons", self.pipeline.forwarded_buttons() as u64);
        w.kv_u("consumer", self.pipeline.forwarded_consumer() as u64);
        w.kv(
            "extra_buttons",
            if self.pipeline.extra_button_mode() == ExtraButtonMode::Mouse {
                "mouse"
            } else {
                "consumer"
            },
        );
        w.end_object();
        let mut interfaces: [hal::hal_usb_interface_t; 16] = zero();
        let count = hw::usb_list(&mut interfaces);
        let mut keyboards = 0u32;
        let mut mice = 0u32;
        for item in interfaces.iter().take(count) {
            keyboards += item.keyboard as u32;
            mice += item.mouse as u32;
        }
        w.key("usb").begin_object();
        w.kv_bool("hub_support", hw::usb_hub_support());
        w.kv_u("interfaces", count as u64);
        w.kv_u("keyboards", keyboards as u64);
        w.kv_u("mice", mice as u64);
        w.end_object();
        w.key("config").begin_object();
        w.kv_u("settle_ms", self.config.settle_ms as u64);
        w.kv_u("cooldown_ms", self.config.cooldown_ms as u64);
        w.end_object();
        w.end_object();
        if w.ok() {
            Some(w.as_str().to_string())
        } else {
            None
        }
    }

    fn stats_json(&self) -> Option<String> {
        let mut buf = [0u8; 4096];
        let mut w = JsonWriter::new(&mut buf);
        w.begin_object();
        w.kv_u("usb_inputs", self.usb_inputs as u64);
        w.kv_u("usb_transfer_errors", self.usb_transfer_errors as u64);
        w.kv_u("queue_drops", hw::queue_drops() as u64);
        w.kv_u("notifies", self.notifies as u64);
        w.kv_u("notify_no_buffers", self.notify_no_buffers as u64);
        w.kv_u("notify_errors", self.notify_errors as u64);
        w.kv_u("not_subscribed", self.not_subscribed as u64);
        w.kv_u("inputs_while_unlinked", self.inputs_while_unlinked as u64);
        let s: &SchedulerStats = self.scheduler.stats();
        w.key("scheduler").begin_object();
        w.kv_u("depth", self.scheduler.depth() as u64);
        w.kv_u("max_depth", s.max_depth as u64);
        w.kv_u("per_interval", self.scheduler.reports_per_interval() as u64);
        w.kv_u("keyboard_overwritten", s.keyboard_overwritten as u64);
        w.kv_u("mouse_merged", s.mouse_merged as u64);
        w.kv_u("mouse_frames_overwritten", s.mouse_frames_overwritten as u64);
        w.kv_u("mouse_deadline_sends", s.mouse_deadline_sends as u64);
        w.end_object();
        w.key("latency_us").begin_object();
        for (i, name) in ["keyboard", "mouse", "consumer"].iter().enumerate() {
            let l = &self.latency[i];
            w.key(*name).begin_object();
            w.kv_u("count", l.count as u64);
            w.kv_u("max", l.max_us as u64);
            w.kv_u("mean", if l.count == 0 { 0 } else { l.sum_us / l.count as u64 });
            w.key("buckets").begin_array();
            for b in l.buckets.iter() {
                w.unum(*b as u64);
            }
            w.end_array();
            w.end_object();
        }
        w.end_object();
        w.key("bucket_edges").begin_array();
        for edge in LATENCY_EDGES_US {
            w.unum(edge as u64);
        }
        w.end_array();
        w.end_object();
        if w.ok() {
            Some(w.as_str().to_string())
        } else {
            None
        }
    }

    fn usb_json(&self) -> Option<String> {
        let mut interfaces: [hal::hal_usb_interface_t; 16] = zero();
        let count = hw::usb_list(&mut interfaces);
        let mut buf = [0u8; 4096];
        let mut w = JsonWriter::new(&mut buf);
        w.begin_object();
        w.kv_bool("hub_support", hw::usb_hub_support());
        w.key("interfaces").begin_array();
        for item in interfaces.iter().take(count) {
            w.begin_object();
            w.kv_u("source", item.source as u64);
            w.kv_u("addr", item.device_address as u64);
            w.kv_u("iface", item.interface as u64);
            w.kv_u("vid", item.vid as u64);
            w.kv_u("pid", item.pid as u64);
            w.kv_bool("keyboard", item.keyboard);
            w.kv_bool("mouse", item.mouse);
            w.kv_bool("consumer", item.consumer);
            w.kv_bool("led", item.led_output);
            w.kv_bool("boot", item.boot_protocol);
            w.kv_u("reports", item.reports as u64);
            w.kv_u("undecoded", item.undecoded as u64);
            w.kv_u("transfer_errors", item.transfer_errors as u64);
            w.kv_u("led_writes", item.led_writes as u64);
            w.kv_u("led_failures", item.led_failures as u64);
            w.end_object();
        }
        w.end_array();
        w.end_object();
        if w.ok() {
            Some(w.as_str().to_string())
        } else {
            None
        }
    }

    fn events_json(&self, since: u32) -> String {
        let oldest = if self.event_seq > EVENT_RING as u32 {
            self.event_seq - EVENT_RING as u32
        } else {
            1
        };
        let since = since.max(oldest).min(self.event_seq);
        let mut buf = [0u8; 4096];
        let mut w = JsonWriter::new(&mut buf);
        w.begin_object();
        w.kv_u("oldest", oldest as u64);
        w.key("events").begin_array();
        let mut next = since;
        for (seq, line) in self.events.iter() {
            if *seq < since {
                continue;
            }
            if w.size() + line.len() + 64 >= 4096 {
                break;
            }
            w.raw(line);
            next = *seq + 1;
        }
        w.end_array();
        w.kv_u("next", next as u64);
        w.end_object();
        w.as_str().to_string()
    }

    fn history_json(&self) -> String {
        let mut buf = [0u8; 4096];
        let mut w = JsonWriter::new(&mut buf);
        w.begin_object();
        w.kv_u("total", self.history_total as u64);
        w.key("reports").begin_array();
        let take = self.history.len().min(24);
        for h in self.history.iter().skip(self.history.len() - take) {
            w.begin_object();
            w.kv(
                "kind",
                match h.kind {
                    ReportKind::Keyboard => "keyboard",
                    ReportKind::Mouse => "mouse",
                    ReportKind::Consumer => "consumer",
                },
            );
            w.kv_u("ingress_us", h.ingress_us as u64);
            w.kv_u("latency_us", h.sent_us.wrapping_sub(h.ingress_us) as u64);
            match h.kind {
                ReportKind::Keyboard => {
                    w.kv_u("modifiers", h.modifiers as u64);
                    w.key("keys").hex(&h.keys);
                }
                ReportKind::Mouse => {
                    w.kv_u("buttons", h.buttons as u64);
                    w.kv_i("x", h.x as i64);
                    w.kv_i("y", h.y as i64);
                    w.kv_i("wheel", h.wheel as i64);
                }
                ReportKind::Consumer => {
                    w.kv_u("consumer", h.consumer as u64);
                }
            }
            w.end_object();
        }
        w.end_array();
        w.end_object();
        w.as_str().to_string()
    }

    fn receivers_json(&self) -> String {
        let mut buf = [0u8; 4096];
        let len = hw::hub_json(&mut buf, hw::now_ms());
        if len >= 0 {
            String::from_utf8_lossy(&buf[..len as usize]).into_owned()
        } else {
            "{}".to_string()
        }
    }

    fn telemetry_json(&self, since: u32) -> Option<String> {
        let now = hw::now_ms();
        let mut buf = [0u8; 3072];
        let len = hw::hub_telemetry_json(&mut buf, now, since);
        if len < 0 {
            return None;
        }
        let mouse = &self.latency[report_kind(ReportKind::Mouse) as usize];
        Some(format!(
            "{{\"up_ms\":{},\"fw\":\"{}\",\"slot\":{},\"usb_inputs\":{},\"usb_errors\":{},\"queue_drops\":{},\"key_repeats\":{},\"ble\":{{\"sent\":{},\"no_buffers\":{},\"errors\":{},\"mouse_mean_us\":{},\"mouse_max_us\":{}}},\"hub\":{}}}",
            now,
            fw_version(),
            self.link.snapshot(now).active_slot + 1,
            self.usb_inputs,
            self.usb_transfer_errors,
            hw::queue_drops(),
            self.key_repeats,
            self.notifies,
            self.notify_no_buffers,
            self.notify_errors,
            if mouse.count == 0 { 0 } else { mouse.sum_us / mouse.count as u64 },
            mouse.max_us,
            String::from_utf8_lossy(&buf[..len as usize])
        ))
    }

    fn stalls_json(&self) -> Option<String> {
        let mut buf = [0u8; 4096];
        let len = hw::hub_stalls_json(&mut buf, hw::now_ms());
        if len < 0 {
            return None;
        }
        Some(String::from_utf8_lossy(&buf[..len as usize]).into_owned())
    }

    fn swap_slots(&mut self, a: i32, b: i32) {
        self.drain_actions();
        let now = hw::now_ms();
        let applied_before = self.link.snapshot(now).applied_slot;
        let _ = hw::slots_swap(a, b);
        self.link.swap_slots(a, b);
        hw::hub_swap(a, b);
        self.led_cache.swap(a as usize, b as usize);
        self.committed_slot = remap(self.committed_slot, a, b);
        self.previous_slot = remap(self.previous_slot, a, b);
        let s = self.link.snapshot(now);
        let _ = hw::slots_save_active_slot(s.active_slot);
        if applied_before == a || applied_before == b {
            let name = hw::slots_name(s.applied_slot);
            if let Ok(c) = CString::new(name) {
                hw::ble_set_device_name(&c);
            }
        }
        self.emit_event(
            "slots_swapped",
            &format!(",\"a\":{},\"b\":{},\"active_slot\":{}", a + 1, b + 1, s.active_slot + 1),
        );
    }

    fn handle_command(&mut self, line: &str) {
        let (id, argv, text_rest) = tokenize(line);
        let Some(command) = argv.first().copied() else {
            return;
        };
        let now = hw::now_ms();
        match command {
            "hello" => {
                let result = self.hello_json();
                self.reply_ok(id, &result);
            }
            "state" => match self.state_json() {
                Some(result) => self.reply_ok(id, &result),
                None => self.reply_error(id, "state too large"),
            },
            "stats" => {
                if argv.get(1) == Some(&"reset") {
                    for l in self.latency.iter_mut() {
                        *l = LatencyStats::default();
                    }
                    self.usb_inputs = 0;
                    self.notifies = 0;
                    self.notify_no_buffers = 0;
                    self.notify_errors = 0;
                    self.not_subscribed = 0;
                    self.inputs_while_unlinked = 0;
                    self.usb_transfer_errors = 0;
                    hw::reset_queue_drops();
                    hw::hub_reset_stats();
                }
                match self.stats_json() {
                    Some(result) => self.reply_ok(id, &result),
                    None => self.reply_error(id, "stats too large"),
                }
            }
            "events" => {
                let since = argv.get(1).and_then(|s| s.parse::<u32>().ok()).unwrap_or(0);
                let result = self.events_json(since);
                self.reply_ok(id, &result);
            }
            "history" => {
                let result = self.history_json();
                self.reply_ok(id, &result);
            }
            "usb" => match self.usb_json() {
                Some(result) => self.reply_ok(id, &result),
                None => self.reply_error(id, "usb too large"),
            },
            "receivers" => {
                let result = self.receivers_json();
                self.reply_ok(id, &result);
            }
            "rate" => {
                let mbps = match argv.get(1).copied() {
                    Some("auto") => 0,
                    Some("1") => 1,
                    Some("6") => 6,
                    Some("12") => 12,
                    Some("24") => 24,
                    _ => {
                        self.reply_error(id, "rate auto|1|6|12|24");
                        return;
                    }
                };
                hw::hub_force_rate(mbps);
                self.reply_ok(id, "");
            }
            "bench" => {
                let mut buf = [0u8; 512];
                let len = hw::bench_json(&mut buf);
                if len < 0 {
                    self.reply_error(id, "bench failed");
                } else {
                    self.reply_ok(id, &String::from_utf8_lossy(&buf[..len as usize]));
                }
            }
            "telemetry" => {
                let since = argv.get(1).and_then(|s| s.parse::<u32>().ok()).unwrap_or(0);
                match self.telemetry_json(since) {
                    Some(result) => self.reply_ok(id, &result),
                    None => self.reply_error(id, "telemetry too large"),
                }
            }
            "stalls" => {
                if argv.get(1) == Some(&"reset") {
                    hw::hub_reset_stalls();
                }
                match self.stalls_json() {
                    Some(result) => self.reply_ok(id, &result),
                    None => self.reply_error(id, "stalls too large"),
                }
            }
            "receiver" if argv.get(1) == Some(&"issue") => {
                let slot = argv.get(2).map(|s| parse_slot(*s)).unwrap_or(-1);
                let mac = argv.get(3).and_then(|s| parse_mac(*s));
                let Some(mac) = mac else {
                    self.reply_error(id, "receiver issue N aa:bb:cc:dd:ee:ff");
                    return;
                };
                if slot < 0 {
                    self.reply_error(id, "receiver issue N aa:bb:cc:dd:ee:ff");
                    return;
                }
                if self.link.slot_occupied(slot) || hw::hub_slot_of(&mac) >= 0 {
                    self.reply_error(id, "slot or receiver already bound; clear it first");
                    return;
                }
                let Some((binding, mut request)) = self.new_binding(slot, &mac) else {
                    self.reply_error(id, "radio or store unavailable");
                    return;
                };
                if hw::slots_set_receiver(slot, &binding) != 0 {
                    self.reply_error(id, "radio or store unavailable");
                    return;
                }
                self.finish_binding(slot, &binding);
                let mut bind_request = BindRequest::default();
                bind_request.router_mac = request.router_mac;
                bind_request.channel = request.channel;
                bind_request.slot = request.slot;
                bind_request.key = request.key;
                bind_request.router_epoch = request.router_epoch;
                let mut blob = encode_bind(&bind_request);
                let mut out = [0u8; 96];
                let mut w = JsonWriter::new(&mut out);
                w.begin_object();
                w.kv_i("slot", slot as i64 + 1);
                w.key("bind").hex(&blob);
                w.end_object();
                self.emit_event(
                    "receiver_bound",
                    &format!(",\"slot\":{},\"mac\":\"{}\",\"via\":\"console\"", slot + 1, mac_str(&mac)),
                );
                self.reply_ok(id, w.as_str());
                drop(w);
                wipe(&mut out);
                wipe(&mut blob);
                wipe(&mut bind_request.key);
                wipe(&mut request.key);
            }
            "receiver" if argv.get(1) == Some(&"power") => {
                let slot = argv.get(2).map(|s| parse_slot(*s)).unwrap_or(-1);
                let level = argv.get(3).and_then(|s| match *s {
                    "low" => Some(0u8),
                    "default" => Some(1),
                    "high" => Some(2),
                    _ => None,
                });
                let Some(level) = level else {
                    self.reply_error(id, "receiver power N low|default|high");
                    return;
                };
                if slot < 0 {
                    self.reply_error(id, "receiver power N low|default|high");
                    return;
                }
                if hw::slots_set_receiver_tx_level(slot, level) != 0 {
                    self.reply_error(id, "no receiver on that slot");
                    return;
                }
                hw::hub_set_tx_level(slot, level);
                let dbm = [9u8, 12, 15][level as usize];
                self.emit_event(
                    "receiver_power",
                    &format!(
                        ",\"slot\":{},\"power\":\"{}\",\"dbm\":{}",
                        slot + 1,
                        tx_level_name(level),
                        dbm
                    ),
                );
                let mut out = [0u8; 96];
                let mut w = JsonWriter::new(&mut out);
                w.begin_object();
                w.kv_i("slot", slot as i64 + 1);
                w.kv("power", tx_level_name(level));
                w.kv_u("dbm", dbm as u64);
                w.end_object();
                self.reply_ok(id, w.as_str());
            }
            "select" => {
                let slot = argv.get(1).map(|s| parse_slot(*s)).unwrap_or(-1);
                if slot < 0 {
                    self.reply_error(id, "slot must be 1-6");
                    return;
                }
                self.link.request_select(slot, false, now);
                self.reply_ok(id, "");
            }
            "next" => {
                self.link.request_next(false, now);
                self.reply_ok(id, "");
            }
            "pair" => {
                if let Some(argument) = argv.get(1).copied() {
                    self.pair_io = match argument {
                        "keyboard" => PairIo::Keyboard,
                        "none" => PairIo::None,
                        _ => PairIo::Auto,
                    };
                }
                self.link.request_pair(now);
                self.reply_ok(id, "");
            }
            "cancel" => {
                self.link.request_cancel_pairing(now);
                self.reply_ok(id, "");
            }
            "label" => {
                let slot = argv.get(1).map(|s| parse_slot(*s)).unwrap_or(-1);
                if slot < 0 {
                    self.reply_error(id, "slot must be 1-6");
                    return;
                }
                let label = text_rest.unwrap_or("");
                let c = CString::new(label).unwrap_or_default();
                if hw::slots_set_label(slot, &c) != 0 {
                    self.reply_error(id, "store failed");
                    return;
                }
                let mut info: hal::hal_slot_info_t = zero();
                hw::slots_info(slot, &mut info);
                let label = hw::slot_label(&info);
                self.emit_event(
                    "slot_labelled",
                    &format!(",\"slot\":{},\"label\":\"{}\"", slot + 1, json_escape(&label)),
                );
                let mut out = [0u8; 256];
                let mut w = JsonWriter::new(&mut out);
                w.begin_object();
                w.kv_i("slot", slot as i64 + 1);
                w.kv("label", &label);
                w.end_object();
                self.reply_ok(id, w.as_str());
            }
            "color" => {
                let slot = argv.get(1).map(|s| parse_slot(*s)).unwrap_or(-1);
                let color = argv.get(2).map(|s| palette::find(*s)).unwrap_or(palette::NONE);
                if slot < 0 {
                    self.reply_error(id, "slot must be 1-6");
                    return;
                }
                if color == palette::NONE {
                    self.reply_error(id, "colour must be red, green, blue, white, cyan, orange, purple or magenta");
                    return;
                }
                let err = hw::slots_set_color(slot, color);
                if err != 0 {
                    self.reply_error(
                        id,
                        if err == 0x103 {
                            "another slot has that colour"
                        } else {
                            "store failed"
                        },
                    );
                    return;
                }
                if self.link.snapshot(now).applied_slot == slot {
                    let name = hw::slots_name(slot);
                    if let Ok(c) = CString::new(name) {
                        hw::ble_set_device_name(&c);
                    }
                }
                self.emit_event(
                    "slot_color",
                    &format!(
                        ",\"slot\":{},\"color\":\"{}\",\"name\":\"{}\"",
                        slot + 1,
                        hw::slots_color_name(slot),
                        hw::slots_name(slot)
                    ),
                );
                let mut out = [0u8; 256];
                let mut w = JsonWriter::new(&mut out);
                w.begin_object();
                w.kv_i("slot", slot as i64 + 1);
                w.kv("color", &hw::slots_color_name(slot));
                w.kv("name", &hw::slots_name(slot));
                w.end_object();
                self.reply_ok(id, w.as_str());
            }
            "swap" => {
                let a = argv.get(1).map(|s| parse_slot(*s)).unwrap_or(-1);
                let b = argv.get(2).map(|s| parse_slot(*s)).unwrap_or(-1);
                if a < 0 || b < 0 {
                    self.reply_error(id, "slots must be 1-6");
                    return;
                }
                if self.link.snapshot(now).pairing_slot >= 0 {
                    self.reply_error(id, "pairing in progress");
                    return;
                }
                if self.pending_bind.active {
                    self.reply_error(id, "receiver binding in progress");
                    return;
                }
                self.swap_slots(a, b);
                self.reply_ok(id, "");
            }
            "clear" => {
                let slot = argv
                    .get(1)
                    .map(|s| parse_slot(*s))
                    .unwrap_or(self.link.snapshot(now).active_slot);
                if slot < 0 {
                    self.reply_error(id, "slot must be 1-6");
                    return;
                }
                self.link.request_clear(slot, now);
                self.reply_ok(id, "");
            }
            "passkey" => {
                if !self.conn.up || !self.pipeline.passkey_capture() {
                    self.reply_error(id, "no passkey requested");
                    return;
                }
                let Some(digits) = argv.get(1) else {
                    self.reply_error(id, "passkey DIGITS");
                    return;
                };
                let value = digits.parse::<u32>().unwrap_or(0);
                let err = hw::ble_inject_passkey(self.conn.handle, value);
                self.emit_event(
                    "passkey_submitted",
                    &format!(",\"source\":\"console\",\"ok\":{}", err == 0),
                );
                if err == 0 {
                    self.reply_ok(id, "");
                } else {
                    self.reply_error(id, "passkey injection failed");
                }
            }
            "inject" => self.inject_command(id, &argv, text_rest),
            "config" => self.config_command(id, &argv),
            "reboot" => {
                self.reply_ok(id, "");
                std::thread::sleep(Duration::from_millis(100));
                unsafe { esp_idf_svc::sys::esp_restart() };
            }
            "factory_reset" => {
                if argv.get(1) != Some(&"confirm") {
                    self.reply_error(id, "factory_reset confirm");
                    return;
                }
                hw::slots_factory_reset();
                hw::slots_save_active_slot(0);
                self.reply_ok(id, "");
                std::thread::sleep(Duration::from_millis(100));
                unsafe { esp_idf_svc::sys::esp_restart() };
            }
            "help" => self.reply_ok(
                id,
                "\"hello | state | stats [reset] | events [since] | history | usb | select N | next | pair [auto|keyboard|none] | cancel | clear [N] | label N [TEXT] | swap A B | color N NAME | receiver power N low|default|high | passkey DIGITS | receivers | stalls [reset] | telemetry [since] | rate auto|1|6|12|24 | bench | receiver issue N MAC | inject key|keys|text|mouse|click|consumer|release ... | config [k v] | reboot | factory_reset confirm\"",
            ),
            _ => self.reply_error(id, "unknown command; try help"),
        }
    }

    fn config_command(&mut self, id: u32, argv: &[&str]) {
        if argv.len() >= 3 {
            let value = parse_i32(argv[2]);
            let key = argv[1];
            if key == "extra_buttons" {
                self.config.extra_buttons = if argv[2] == "mouse" { 1 } else { 0 };
                self.pipeline.set_extra_button_mode(if self.config.extra_buttons == 1 {
                    ExtraButtonMode::Mouse
                } else {
                    ExtraButtonMode::Consumer
                });
            } else if key == "settle_ms" && (0..=5000).contains(&value) {
                self.config.settle_ms = value as u16;
            } else if key == "cooldown_ms" && (0..=5000).contains(&value) {
                self.config.cooldown_ms = value as u16;
            } else if key == "hotkey_tap" {
                match parse_hotkey_action(argv[2]) {
                    Some(a) => self.config.hotkeys.tap = a,
                    None => {
                        self.config_help(id);
                        return;
                    }
                }
            } else if key == "hotkey_double_tap" {
                match parse_hotkey_action(argv[2]) {
                    Some(a) => self.config.hotkeys.double_tap = a,
                    None => {
                        self.config_help(id);
                        return;
                    }
                }
            } else if key == "hotkey_hold" {
                match parse_hotkey_action(argv[2]) {
                    Some(a) => self.config.hotkeys.hold = a,
                    None => {
                        self.config_help(id);
                        return;
                    }
                }
            } else if key == "hotkey_digits" && (argv[2] == "on" || argv[2] == "off") {
                self.config.hotkeys.digit_select = argv[2] == "on";
            } else if key == "hotkey_keys"
                && (argv[2] == "both" || argv[2] == "scroll_lock" || argv[2] == "pause")
            {
                self.config.hotkeys.scroll_lock = argv[2] != "pause";
                self.config.hotkeys.pause = argv[2] != "scroll_lock";
            } else {
                self.config_help(id);
                return;
            }
            self.pipeline.set_hotkeys(self.config.hotkeys);
            let mut timing = *self.link.timing();
            timing.settle_ms = self.config.settle_ms as u32;
            timing.cooldown_ms = self.config.cooldown_ms as u32;
            self.link.set_timing(timing);
            let cfg = self.config.to_hal();
            hw::slots_save_config(&cfg);
        }
        let h = self.config.hotkeys;
        let mut out = [0u8; 512];
        let mut w = JsonWriter::new(&mut out);
        w.begin_object();
        w.kv(
            "extra_buttons",
            if self.config.extra_buttons == 1 { "mouse" } else { "consumer" },
        );
        w.kv_u("settle_ms", self.config.settle_ms as u64);
        w.kv_u("cooldown_ms", self.config.cooldown_ms as u64);
        w.kv("hotkey_tap", hotkey_action_name(h.tap));
        w.kv("hotkey_double_tap", hotkey_action_name(h.double_tap));
        w.kv("hotkey_hold", hotkey_action_name(h.hold));
        w.kv("hotkey_digits", if h.digit_select { "on" } else { "off" });
        w.kv(
            "hotkey_keys",
            if h.scroll_lock && h.pause {
                "both"
            } else if h.scroll_lock {
                "scroll_lock"
            } else {
                "pause"
            },
        );
        w.end_object();
        self.reply_ok(id, w.as_str());
    }

    fn config_help(&self, id: u32) {
        self.reply_error(
            id,
            "config extra_buttons consumer|mouse | settle_ms N | cooldown_ms N | hotkey_tap|hotkey_double_tap|hotkey_hold previous|next|bypass|pair_clear|none | hotkey_digits on|off | hotkey_keys both|scroll_lock|pause",
        );
    }

    fn inject_command(&mut self, id: u32, argv: &[&str], rest: Option<&str>) {
        if argv.len() < 2 {
            self.reply_error(id, "inject key|keys|text|mouse|consumer|release ...");
            return;
        }
        match argv[1] {
            "key" if argv.len() >= 3 => {
                let key = parse_i32(argv[2]) as u8;
                let mods = if argv.len() >= 4 { parse_i32(argv[3]) as u8 } else { 0 };
                self.inject_tap(mods, key);
            }
            "keys" if argv.len() >= 3 => {
                let mut state = KeyboardState::default();
                state.modifiers = parse_i32(argv[2]) as u8;
                for (i, arg) in argv.iter().skip(3).take(MAX_KEYS).enumerate() {
                    state.keys[i] = parse_i32(*arg) as u8;
                }
                self.inject_state(state);
            }
            "text" => {
                if let Some(text) = rest {
                    let bytes = text.as_bytes();
                    let mut i = 0;
                    while i < bytes.len() {
                        if bytes[i] == b'\\' && i + 1 < bytes.len() && bytes[i + 1] == b'n' {
                            self.inject_tap(0, usage::ENTER);
                            i += 2;
                            continue;
                        }
                        let c = text[i..].chars().next().unwrap_or('\0');
                        let mut modifiers = 0u8;
                        let mut key = 0u8;
                        if char_to_usage(c, &mut modifiers, &mut key) {
                            self.inject_tap(modifiers, key);
                        }
                        i += c.len_utf8();
                    }
                }
            }
            "mouse" if argv.len() >= 4 => {
                let mut input = DecodedInput::default();
                input.has_mouse = true;
                input.mouse.x = parse_i32(argv[2]);
                input.mouse.y = parse_i32(argv[3]);
                input.mouse.wheel = if argv.len() >= 5 { parse_i32(argv[4]) } else { 0 };
                input.mouse.buttons = if argv.len() >= 6 { parse_i32(argv[5]) as u8 } else { 0 };
                self.handle_usb_input(InputPipeline::INJECTED_SOURCE, input, hw::now_us());
            }
            "click" if argv.len() >= 3 => {
                let mut input = DecodedInput::default();
                input.has_mouse = true;
                input.mouse.buttons = parse_i32(argv[2]) as u8;
                self.handle_usb_input(InputPipeline::INJECTED_SOURCE, input, hw::now_us());
                input.mouse.buttons = 0;
                self.handle_usb_input(InputPipeline::INJECTED_SOURCE, input, hw::now_us());
            }
            "consumer" if argv.len() >= 3 => {
                let mut input = DecodedInput::default();
                input.has_consumer = true;
                input.consumer = parse_i32(argv[2]) as u16;
                self.handle_usb_input(InputPipeline::INJECTED_SOURCE, input, hw::now_us());
                input.consumer = 0;
                self.handle_usb_input(InputPipeline::INJECTED_SOURCE, input, hw::now_us());
            }
            "release" => {
                let mut input = DecodedInput::default();
                input.has_keyboard = true;
                input.has_mouse = true;
                input.has_consumer = true;
                self.handle_usb_input(InputPipeline::INJECTED_SOURCE, input, hw::now_us());
            }
            _ => {
                self.reply_error(id, "bad inject arguments");
                return;
            }
        }
        self.reply_ok(id, "");
    }

    fn inject_state(&mut self, keyboard: KeyboardState) {
        let mut input = DecodedInput::default();
        input.has_keyboard = true;
        input.keyboard = keyboard;
        self.handle_usb_input(InputPipeline::INJECTED_SOURCE, input, hw::now_us());
    }

    fn inject_tap(&mut self, modifiers: u8, key: u8) {
        let mut down = KeyboardState::default();
        down.modifiers = modifiers;
        down.keys[0] = key;
        self.inject_state(down);
        self.inject_state(KeyboardState::default());
    }
}

fn remap(slot: i32, a: i32, b: i32) -> i32 {
    if slot == a {
        b
    } else if slot == b {
        a
    } else {
        slot
    }
}

fn mac_str(mac: &[u8; 6]) -> String {
    format!(
        "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
    )
}

fn wipe(bytes: &mut [u8]) {
    for byte in bytes {
        unsafe { std::ptr::write_volatile(byte, 0) };
    }
}

fn tokenize(line: &str) -> (u32, Vec<&str>, Option<&str>) {
    let bytes = line.as_bytes();
    let mut argv: Vec<&str> = Vec::new();
    let mut id = 0u32;
    let mut text_rest = None;
    let mut i = 0usize;
    while i < bytes.len() && argv.len() < 10 {
        while i < bytes.len() && (bytes[i] == b' ' || bytes[i] == b'\t') {
            i += 1;
        }
        if i >= bytes.len() {
            break;
        }
        if argv.len() == 2
            && ((argv[0] == "inject" && argv[1] == "text") || argv[0] == "label")
        {
            text_rest = Some(&line[i..]);
            break;
        }
        let start = i;
        while i < bytes.len() && bytes[i] != b' ' && bytes[i] != b'\t' {
            i += 1;
        }
        let token = &line[start..i];
        argv.push(token);
        if i < bytes.len() {
            i += 1;
        }
        if argv.len() == 1 && id == 0 && token.as_bytes().first().map(|b| b.is_ascii_digit()).unwrap_or(false) {
            id = token.parse().unwrap_or(0);
            argv.clear();
        }
    }
    (id, argv, text_rest)
}

fn main() {
    esp_idf_svc::sys::link_patches();
    esp_idf_svc::log::EspLogger::initialize_default();

    hw::event_init();
    if hw::nvs_init() != 0 {
        log::error!("NVS unusable; slot bonds may be lost");
    }
    if hw::slots_init() != 0 {
        log::error!("slot store init failed");
    }
    hw::slots_install_ble_store();
    let _ = hw::console_init();
    let _ = hw::indicator_init();
    if hw::ble_init() != 0 {
        log::error!("BLE init failed");
    }
    if hw::usb_init() != 0 {
        log::error!("USB host init failed");
    }

    // A plain FreeRTOS task: `std::thread::spawn` asserts in its spawn-hook TLS
    // allocation on this ESP-IDF/Rust combination, rebooting the router before
    // it can serve.
    unsafe { hal::hal_router_task_start(Some(router_task)) };
    log::error!("router task not started");
}

unsafe extern "C" fn router_task(_: *mut core::ffi::c_void) {
    Router::new().run()
}
