//! Receiver application in Rust.
//!
//! Policy comes from `hidrouter-core`; the hardware shim (`hidrouter_hal`)
//! keeps the proven TinyUSB HID, ESP-NOW/AES-CCM and WS2812 drivers.

use std::ffi::{c_char, CStr, CString};
use std::collections::VecDeque;
use std::sync::Mutex;
use std::time::Duration;

use hidrouter_core::dongle::{
    decode_bind, decode_header, decode_state, encode_bind, encode_identity, encode_status, message_type,
    BindRequest, Direction, MessageType, ReceiverCore, ReplayGuard,
};
use hidrouter_core::palette;

use esp_idf_svc::sys::hidrouter_hal as hal;

const NS: &[u8] = b"hidrx\0";
const NS_EPOCH: &[u8] = b"hidrx_rf\0";
const KEY_BIND: &[u8] = b"bind\0";
const KEY_POWER_ECO: &[u8] = b"power_eco\0";
const KEY_LED_COLOR: &[u8] = b"led_color\0";
const KEY_TX_DBM: &[u8] = b"tx_dbm\0";

fn fw_version() -> &'static str {
    option_env!("HIDRTR_FW_VERSION").unwrap_or("0.0.0-dev")
}

fn fw_major() -> u8 {
    option_env!("HIDRTR_FW_MAJOR")
        .and_then(|value| value.parse().ok())
        .unwrap_or(0)
}

fn fw_minor() -> u8 {
    option_env!("HIDRTR_FW_MINOR")
        .and_then(|value| value.parse().ok())
        .unwrap_or(0)
}

const DIR_TO_RECEIVER: u8 = Direction::ToReceiver as u8;
const DIR_TO_ROUTER: u8 = Direction::ToRouter as u8;

const EV_RADIO_RX: u8 = 0;
const EV_RADIO_SENT: u8 = 1;
const EV_USB_STATE: u8 = 2;
const EV_BIND: u8 = 3;
const EV_UNBIND: u8 = 4;
const EV_COMMAND: u8 = 5;

const MAX_MESSAGE: usize = 32;
const MAX_FRAME: usize = 60;
const IDENTITY_SIZE: usize = 24;

const DOZE_INTERVAL_MS: u16 = 100;
const DOZE_WINDOW_MS: u16 = 10;
const DEFAULT_TX_DBM: i32 = 12;
const DEFAULT_CHANNEL: u8 = 1;
const EVENT_RING: usize = 48;
const REPORT_RING: usize = 128;

static IDENTITY: Mutex<[u8; IDENTITY_SIZE]> = Mutex::new([0u8; IDENTITY_SIZE]);

/// Called from the TinyUSB task on GET_REPORT.
#[no_mangle]
pub extern "C" fn hal_rs_identity(out: *mut u8, cap: u16) -> u16 {
    if out.is_null() || cap == 0 {
        return 0;
    }
    let guard = IDENTITY.lock().unwrap_or_else(|e| e.into_inner());
    let n = (cap as usize).min(guard.len());
    unsafe { std::ptr::copy_nonoverlapping(guard.as_ptr(), out, n) };
    n as u16
}

#[inline]
fn cptr(bytes: &[u8]) -> *const c_char {
    bytes.as_ptr() as *const c_char
}

mod hw {
    use super::{cptr, hal};
    use std::ffi::CStr;

    pub fn now_ms() -> u32 {
        unsafe { hal::hal_now_ms() }
    }

    pub fn now_us() -> u32 {
        unsafe { hal::hal_now_us() }
    }

    pub fn event_init() {
        unsafe { hal::hal_event_init() }
    }

    pub fn event_wait(ev: &mut hal::hal_event_t, timeout_ms: u32) -> bool {
        unsafe { hal::hal_event_wait(ev, timeout_ms) }
    }

    pub fn event_drops() -> u32 {
        unsafe { hal::hal_event_drops() }
    }

    pub fn nvs_init() -> i32 {
        unsafe { hal::hal_nvs_init() }
    }

    pub fn nvs_get_blob(ns: &[u8], key: &[u8], out: &mut [u8], len: &mut usize) -> i32 {
        unsafe { hal::hal_nvs_get_blob(cptr(ns), cptr(key), out.as_mut_ptr(), len) }
    }

    pub fn nvs_set_blob(ns: &[u8], key: &[u8], data: &[u8]) -> i32 {
        unsafe { hal::hal_nvs_set_blob(cptr(ns), cptr(key), data.as_ptr(), data.len()) }
    }

    pub fn nvs_get_u8(ns: &[u8], key: &[u8]) -> Option<u8> {
        let mut value = 0u8;
        let err = unsafe { hal::hal_nvs_get_u8(cptr(ns), cptr(key), &mut value) };
        if err == 0 {
            Some(value)
        } else {
            None
        }
    }

    pub fn nvs_set_u8(ns: &[u8], key: &[u8], value: u8) -> i32 {
        unsafe { hal::hal_nvs_set_u8(cptr(ns), cptr(key), value) }
    }

    pub fn nvs_erase_key(ns: &[u8], key: &[u8]) -> i32 {
        unsafe { hal::hal_nvs_erase_key(cptr(ns), cptr(key)) }
    }

    pub fn usb_init(serial: &CStr) -> i32 {
        unsafe { hal::hal_usb_init(serial.as_ptr()) }
    }

    pub fn usb_send_keyboard(modifiers: u8, keys: &[u8; 6]) -> bool {
        unsafe { hal::hal_usb_send_keyboard(modifiers, keys.as_ptr()) }
    }

    pub fn usb_send_mouse(buttons: u8, x: i16, y: i16, wheel: i8, pan: i8) -> bool {
        unsafe { hal::hal_usb_send_mouse(buttons, x, y, wheel, pan) }
    }

    pub fn usb_send_consumer(usage: u16) -> bool {
        unsafe { hal::hal_usb_send_consumer(usage) }
    }

    pub fn usb_mouse_limit() -> i32 {
        unsafe { hal::hal_usb_mouse_limit() }
    }

    pub fn usb_mounted() -> bool {
        unsafe { hal::hal_usb_mounted() }
    }

    pub fn usb_suspended() -> bool {
        unsafe { hal::hal_usb_suspended() }
    }

    pub fn usb_remote_wakeup_allowed() -> bool {
        unsafe { hal::hal_usb_remote_wakeup_allowed() }
    }

    pub fn usb_leds() -> u8 {
        unsafe { hal::hal_usb_leds() }
    }

    pub fn usb_wake_host() -> bool {
        unsafe { hal::hal_usb_wake_host() }
    }

    pub fn usb_console_line(line: &CStr) {
        unsafe { hal::hal_usb_console_write_line(line.as_ptr()) }
    }

    pub fn usb_reboot_download() {
        unsafe { hal::hal_usb_reboot_to_download_mode() }
    }

    pub fn radio_start(channel: u8) -> i32 {
        unsafe { hal::hal_radio_start(channel) }
    }

    pub fn radio_started() -> bool {
        unsafe { hal::hal_radio_started() }
    }

    pub fn radio_channel() -> u8 {
        unsafe { hal::hal_radio_channel() }
    }

    pub fn radio_set_channel(channel: u8) -> i32 {
        unsafe { hal::hal_radio_set_channel(channel) }
    }

    pub fn radio_add_peer(mac: &[u8; 6]) -> i32 {
        unsafe { hal::hal_radio_add_peer(mac.as_ptr()) }
    }

    pub fn radio_send(mac: &[u8; 6], frame: &[u8]) -> i32 {
        unsafe { hal::hal_radio_send(mac.as_ptr(), frame.as_ptr(), frame.len()) }
    }

    pub fn radio_set_power_save(on: bool, interval_ms: u16, window_ms: u16) -> i32 {
        unsafe { hal::hal_radio_set_power_save(on, interval_ms, window_ms) }
    }

    pub fn radio_set_tx_power(dbm: i32) -> i32 {
        unsafe { hal::hal_radio_set_tx_power(dbm) }
    }

    pub fn radio_station_mac(out: &mut [u8; 6]) {
        unsafe { hal::hal_radio_station_mac(out.as_mut_ptr()) }
    }

    pub fn counter_begin(ns: &[u8]) -> i32 {
        unsafe { hal::hal_counter_begin(cptr(ns)) }
    }

    pub fn counter_epoch() -> u32 {
        unsafe { hal::hal_counter_epoch() }
    }

    pub fn counter_next(direction: u8) -> hal::hal_header_t {
        unsafe { hal::hal_counter_next(direction) }
    }

    pub fn cipher_set_key(key: &[u8; 16]) -> bool {
        unsafe { hal::hal_cipher_set_key(key.as_ptr()) }
    }

    pub fn cipher_clear() {
        unsafe { hal::hal_cipher_clear() }
    }

    pub fn cipher_seal(header: hal::hal_header_t, msg: &[u8], frame: &mut [u8]) -> usize {
        unsafe { hal::hal_cipher_seal(header, msg.as_ptr(), msg.len(), frame.as_mut_ptr(), frame.len()) }
    }

    pub fn cipher_open(
        frame: &[u8],
        header: &mut hal::hal_header_t,
        msg: &mut [u8],
        msg_len: &mut usize,
    ) -> bool {
        unsafe {
            hal::hal_cipher_open(
                frame.as_ptr(),
                frame.len(),
                header,
                msg.as_mut_ptr(),
                msg.len(),
                msg_len,
            )
        }
    }

    pub fn led_init() -> i32 {
        unsafe { hal::hal_led_init() }
    }

    pub fn led_set(r: u8, g: u8, b: u8) {
        unsafe { hal::hal_led_set(r, g, b) }
    }

    pub fn led_set_rgb_order(rgb: bool) {
        unsafe { hal::hal_led_set_rgb_order(rgb) }
    }

    pub fn button_pressed() -> bool {
        unsafe { hal::hal_button_pressed() }
    }

    pub fn temp_init() -> i32 {
        unsafe { hal::hal_temp_init() }
    }

    pub fn temp_celsius() -> i32 {
        unsafe { hal::hal_temp_celsius() }
    }
}

fn zero_event() -> hal::hal_event_t {
    unsafe { std::mem::zeroed() }
}

fn mac_colon(mac: &[u8; 6]) -> String {
    format!(
        "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
    )
}

fn mac_plain(mac: &[u8; 6]) -> String {
    format!(
        "{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
    )
}

fn wipe(bytes: &mut [u8]) {
    for byte in bytes {
        unsafe { std::ptr::write_volatile(byte, 0) };
    }
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

fn parse_hex_bind(text: &str) -> Option<BindRequest> {
    let bytes = text.as_bytes();
    let expected = 36 * 2;
    if bytes.len() != expected {
        return None;
    }
    let mut blob = [0u8; 36];
    for i in 0..36 {
        let hi = hex_val(bytes[2 * i])?;
        let lo = hex_val(bytes[2 * i + 1])?;
        blob[i] = (hi << 4) | lo;
    }
    let result = decode_bind(&blob);
    wipe(&mut blob);
    result
}

struct View {
    bound: bool,
    color: u8,
    router_online: bool,
    selected: bool,
    bound_at_ms: u32,
}

const LED_OFF: (u8, u8, u8) = (0, 0, 0);
const LED_WHITE: (u8, u8, u8) = (24, 24, 24);

fn dim(color: (u8, u8, u8)) -> (u8, u8, u8) {
    (color.0 / 6, color.1 / 6, color.2 / 6)
}

fn quarter(color: (u8, u8, u8)) -> (u8, u8, u8) {
    fn q(x: u8) -> u8 {
        if x == 0 {
            0
        } else {
            (x + 3) / 4
        }
    }
    (q(color.0), q(color.1), q(color.2))
}

fn state_key(view: &View, holding: bool) -> u32 {
    (holding as u32)
        | ((view.bound as u32) << 1)
        | ((view.router_online as u32) << 2)
        | ((view.selected as u32) << 3)
        | ((view.color as u32) << 8)
        | view.bound_at_ms.wrapping_shl(16)
}

fn compute_led(view: &View, t_ms: u32, holding: bool) -> (u8, u8, u8) {
    if holding {
        return LED_WHITE;
    }
    if !view.bound || !palette::valid(view.color) {
        return if t_ms % 2000 < 100 { LED_WHITE } else { LED_OFF };
    }
    let p = palette::rgb(view.color);
    let color = (p.r, p.g, p.b);
    if view.bound_at_ms != 0 && t_ms.wrapping_sub(view.bound_at_ms) < 900 {
        return if ((t_ms.wrapping_sub(view.bound_at_ms)) / 150) % 2 == 0 {
            color
        } else {
            LED_OFF
        };
    }
    if !view.router_online {
        return if t_ms % 1000 < 120 { color } else { LED_OFF };
    }
    if view.selected {
        color
    } else {
        dim(color)
    }
}

#[derive(Clone, Copy)]
struct ReportEntry {
    seq: u32,
    t_ms: u32,
    kind: u8,
    data: [u8; 8],
}

struct App {
    core: ReceiverCore,
    replay: ReplayGuard,
    bound: bool,
    binding: BindRequest,
    mac: [u8; 6],
    color: u8,
    power_eco: bool,
    tx_dbm: i32,
    tx_applied: bool,
    dozing: bool,
    doze_since_ms: u32,
    doze_total_ms: u64,
    doze_entries: u32,

    rssi: i8,
    frames: u32,
    stale: u32,
    auth_failures: u32,
    replays: u32,
    foreign: u32,
    unbound_frames: u32,
    status_sent: u32,
    status_lost: u32,
    usb_reports: u32,
    wakeups: u32,
    event_seq: u32,
    events: VecDeque<(u32, String)>,
    report_seq: u32,
    reports: VecDeque<ReportEntry>,

    bound_at_ms: u32,
    was_online: bool,
    was_selected: bool,

    led_last_ms: u32,
    pressed_ms: u32,
    fired: bool,
    led_key: u32,
    led_changed_ms: u32,
    led_shown: (u8, u8, u8),
}

impl App {
    fn new() -> Self {
        Self {
            core: ReceiverCore::default(),
            replay: ReplayGuard::default(),
            bound: false,
            binding: BindRequest::default(),
            mac: [0; 6],
            color: 0xFF,
            power_eco: true,
            tx_dbm: DEFAULT_TX_DBM,
            tx_applied: false,
            dozing: false,
            doze_since_ms: 0,
            doze_total_ms: 0,
            doze_entries: 0,
            rssi: 0,
            frames: 0,
            stale: 0,
            auth_failures: 0,
            replays: 0,
            foreign: 0,
            unbound_frames: 0,
            status_sent: 0,
            status_lost: 0,
            usb_reports: 0,
            wakeups: 0,
            event_seq: 1,
            events: VecDeque::new(),
            report_seq: 1,
            reports: VecDeque::new(),
            bound_at_ms: 0,
            was_online: false,
            was_selected: false,
            led_last_ms: 0,
            pressed_ms: 0,
            fired: false,
            led_key: u32::MAX,
            led_changed_ms: 0,
            led_shown: (1, 1, 1),
        }
    }

    fn init(&mut self) {
        if hw::nvs_init() != 0 {
            log::error!("NVS unusable; binding may be lost");
        }
        hw::radio_station_mac(&mut self.mac);
        let _ = hw::counter_begin(NS_EPOCH);
        self.core.set_epoch(hw::counter_epoch());

        let mut blob = [0u8; 36];
        let mut len = blob.len();
        if hw::nvs_get_blob(NS, KEY_BIND, &mut blob, &mut len) == 0 {
            if let Some(binding) = decode_bind(&blob[..len]) {
                self.binding = binding;
                self.bound = true;
            }
        }
        wipe(&mut blob);
        if let Some(v) = hw::nvs_get_u8(NS, KEY_POWER_ECO) {
            self.power_eco = v != 0;
        }
        if let Some(v) = hw::nvs_get_u8(NS, KEY_LED_COLOR) {
            self.color = v;
        }
        if let Some(v) = hw::nvs_get_u8(NS, KEY_TX_DBM) {
            if (2..=20).contains(&v) {
                self.tx_dbm = v as i32;
            }
        }
        if self.bound && !self.apply_binding() {
            self.bound = false;
        }
        if !self.bound {
            let _ = hw::radio_start(DEFAULT_CHANNEL);
        }
        let _ = hw::temp_init();
        self.publish();
        self.led_last_ms = hw::now_ms();
    }

    fn apply_binding(&mut self) -> bool {
        if hw::radio_start(self.binding.channel) != 0 {
            return false;
        }
        if hw::radio_channel() != self.binding.channel {
            let _ = hw::radio_set_channel(self.binding.channel);
        }
        if hw::radio_add_peer(&self.binding.router_mac) != 0 {
            return false;
        }
        if !hw::cipher_set_key(&self.binding.key) {
            return false;
        }
        self.replay.reset(self.binding.router_epoch);
        self.core.reset();
        self.core.set_epoch(hw::counter_epoch());
        true
    }

    fn publish(&self) {
        let mut id = hidrouter_core::dongle::Identity::default();
        id.mac = self.mac;
        id.fw_major = fw_major();
        id.fw_minor = fw_minor();
        id.bound = self.bound;
        if self.bound {
            id.router_mac = self.binding.router_mac;
            id.slot = self.binding.slot;
            id.channel = self.binding.channel;
        }
        let bytes = encode_identity(&id);
        *IDENTITY.lock().unwrap_or_else(|e| e.into_inner()) = bytes;
    }

    fn bind(&mut self, mut request: BindRequest, via: &str) {
        let mut blob = encode_bind(&request);
        let err = hw::nvs_set_blob(NS, KEY_BIND, &blob);
        wipe(&mut blob);
        if err == 0 {
            self.binding = request;
            self.bound = self.apply_binding();
        }
        // On a failed NVS write the previous binding stays usable in RAM, as in C.
        self.publish();
        if self.bound {
            self.bound_at_ms = hw::now_ms();
        }
        let name = if self.bound && err == 0 { "bound" } else { "bind_failed" };
        let mut fields = format!(
            ",\"via\":\"{}\",\"slot\":{},\"router\":\"{}\",\"channel\":{}",
            via,
            request.slot as u32 + 1,
            mac_colon(&request.router_mac),
            request.channel
        );
        if err != 0 {
            fields.push_str(&format!(",\"error\":{}", err));
        }
        self.emit_event_fields(name, &fields);
        wipe(&mut request.key);
    }

    fn unbind(&mut self, via: &str) {
        let _ = hw::nvs_erase_key(NS, KEY_BIND);
        let slot = if self.bound { self.binding.slot as u32 + 1 } else { 0 };
        self.bound = false;
        hw::cipher_clear();
        self.binding = BindRequest::default();
        self.core.reset();
        self.publish();
        self.emit_event_fields(
            "unbound",
            &format!(",\"via\":\"{}\",\"slot\":{}", via, slot),
        );
    }

    fn adopt_identity(&mut self) {
        let slot = self.core.slot();
        let color = self.core.color();
        if !self.bound
            || slot < 1
            || slot as usize > 6
            || (slot - 1 == self.binding.slot && color == self.color)
        {
            return;
        }
        let from = self.binding.slot as u32 + 1;
        self.binding.slot = slot - 1;
        self.color = color;
        let blob = encode_bind(&self.binding);
        let _ = hw::nvs_set_blob(NS, KEY_BIND, &blob);
        let _ = hw::nvs_set_u8(NS, KEY_LED_COLOR, color);
        self.publish();
        let color_name = if palette::valid(color) {
            palette::NAMES[color as usize]
        } else {
            ""
        };
        self.emit_event_fields(
            "slot_changed",
            &format!(
                ",\"from\":{},\"slot\":{},\"color\":\"{}\"",
                from, slot, color_name
            ),
        );
    }

    fn on_radio(&mut self, event: &hal::hal_event_t) {
        if !self.bound {
            self.unbound_frames += 1;
            return;
        }
        if event.mac != self.binding.router_mac {
            self.foreign += 1;
            return;
        }
        let len = event.length as usize;
        if len == 0 || len > MAX_FRAME {
            self.auth_failures += 1;
            return;
        }
        let frame = &event.frame[..len];
        let header = match decode_header(frame) {
            Some(h) => h,
            None => {
                self.auth_failures += 1;
                return;
            }
        };
        if header.direction != DIR_TO_RECEIVER {
            self.auth_failures += 1;
            return;
        }
        if !self.replay.would_accept(header.epoch, header.counter) {
            self.replays += 1;
            return;
        }
        let mut plain = [0u8; MAX_MESSAGE];
        let mut plain_len = 0usize;
        let mut opened = hal::hal_header_t {
            direction: 0,
            epoch: 0,
            counter: 0,
        };
        if !hw::cipher_open(frame, &mut opened, &mut plain, &mut plain_len) {
            self.auth_failures += 1;
            return;
        }
        self.replay.commit(header.epoch, header.counter);
        self.rssi = event.rssi;
        self.core.note_router_epoch(header.epoch);

        let msg = &plain[..plain_len];
        match message_type(msg) {
            Some(MessageType::Unbind) => self.unbind("router"),
            Some(MessageType::State) => {
                if let Some(state) = decode_state(msg) {
                    if self.core.on_state(&state, hw::now_ms()) {
                        self.frames += 1;
                        self.adopt_identity();
                    } else {
                        self.stale += 1;
                    }
                }
            }
            _ => {}
        }
    }

    fn usb_backlog(&self) -> bool {
        self.core.pending_keyboard().is_some()
            || self.core.pending_consumer().is_some()
            || self.core.pending_mouse(hw::usb_mouse_limit()).is_some()
    }

    fn flush_usb(&mut self, _now: u32) {
        if self.core.take_wake_request() && hw::usb_suspended() {
            let ok = hw::usb_wake_host();
            if ok {
                self.wakeups += 1;
            }
            self.emit_event_fields(
                "wake_host",
                &format!(
                    ",\"ok\":{},\"allowed\":{}",
                    ok,
                    hw::usb_remote_wakeup_allowed()
                ),
            );
        }
        if let Some(keyboard) = self.core.pending_keyboard() {
            if hw::usb_send_keyboard(keyboard.modifiers, &keyboard.keys) {
                self.core.keyboard_sent(keyboard);
                self.usb_reports += 1;
                let mut data = [0u8; 8];
                data[0] = keyboard.modifiers;
                data[2..8].copy_from_slice(&keyboard.keys);
                self.record(b'k', &data);
            }
        }
        if let Some(consumer) = self.core.pending_consumer() {
            if hw::usb_send_consumer(consumer) {
                self.core.consumer_sent(consumer);
                self.usb_reports += 1;
                self.record(b'c', &[consumer as u8, (consumer >> 8) as u8]);
            }
        }
        let limit = hw::usb_mouse_limit();
        if let Some(mouse) = self.core.pending_mouse(limit) {
            if hw::usb_send_mouse(mouse.buttons, mouse.x, mouse.y, mouse.wheel, mouse.pan) {
                self.core.mouse_sent(&mouse);
                self.usb_reports += 1;
                let data = [
                    mouse.buttons,
                    mouse.x as u8,
                    (mouse.x >> 8) as u8,
                    mouse.y as u8,
                    (mouse.y >> 8) as u8,
                    mouse.wheel as u8,
                    mouse.pan as u8,
                ];
                self.record(b'm', &data);
            }
        }
    }

    fn record(&mut self, kind: u8, data: &[u8]) {
        let mut entry = ReportEntry {
            seq: self.report_seq,
            t_ms: hw::now_ms(),
            kind,
            data: [0; 8],
        };
        let n = data.len().min(8);
        entry.data[..n].copy_from_slice(&data[..n]);
        self.reports.push_back(entry);
        if self.reports.len() > REPORT_RING {
            self.reports.pop_front();
        }
        self.report_seq += 1;
    }

    fn update_power(&mut self, now: u32) {
        let wanted = self.core.tx_dbm();
        if (2..=20).contains(&wanted) && wanted as i32 != self.tx_dbm {
            self.tx_dbm = wanted as i32;
            self.tx_applied = false;
            let _ = hw::nvs_set_u8(NS, KEY_TX_DBM, wanted);
            self.emit_event_fields("tx_power", &format!(",\"dbm\":{}", self.tx_dbm));
        }
        if !self.tx_applied && hw::radio_started() {
            self.tx_applied = hw::radio_set_tx_power(self.tx_dbm) == 0;
        }
        let doze = self.power_eco && hw::radio_started() && (!self.bound || self.core.wants_doze(now));
        if doze == self.dozing {
            return;
        }
        if hw::radio_set_power_save(doze, DOZE_INTERVAL_MS, DOZE_WINDOW_MS) != 0 {
            return;
        }
        self.dozing = doze;
        self.core.set_dozing(doze);
        if doze {
            self.doze_since_ms = now;
            self.doze_entries += 1;
        } else {
            self.doze_total_ms += now.wrapping_sub(self.doze_since_ms) as u64;
        }
        self.emit_event(if doze { "doze" } else { "awake" });
    }

    fn send_status(&mut self, now: u32) {
        if !self.bound || !hw::radio_started() {
            return;
        }
        self.core.set_usb(
            hw::usb_leds(),
            hw::usb_mounted(),
            hw::usb_suspended(),
            hw::usb_remote_wakeup_allowed(),
        );
        self.core.set_radio_info(hw::temp_celsius() as i8, self.tx_dbm as u8);
        let Some(mut status) = self.core.poll_status(now) else {
            return;
        };
        status.fw_major = fw_major();
        status.fw_minor = fw_minor();
        let msg = encode_status(&status);
        let header = hw::counter_next(DIR_TO_ROUTER);
        let mut frame = [0u8; MAX_FRAME];
        let frame_len = hw::cipher_seal(header, &msg, &mut frame);
        if frame_len > 0 && hw::radio_send(&self.binding.router_mac, &frame[..frame_len]) == 0 {
            self.status_sent += 1;
        } else {
            self.status_lost += 1;
        }
    }

    fn effective_color(&self) -> u8 {
        if self.bound && palette::valid(self.color) {
            self.color
        } else if self.bound && (self.binding.slot as usize) < palette::DEFAULTS.len() {
            palette::DEFAULTS[self.binding.slot as usize]
        } else {
            palette::NONE
        }
    }

    fn update_led(&mut self, now: u32) {
        let down = hw::button_pressed();
        let dt = now.wrapping_sub(self.led_last_ms);
        self.led_last_ms = now;
        if down {
            self.pressed_ms = self.pressed_ms.saturating_add(dt);
            if !self.fired && self.pressed_ms >= 3000 {
                self.fired = true;
                self.unbind("button");
            }
        } else {
            self.pressed_ms = 0;
            self.fired = false;
        }
        let holding = down && self.pressed_ms >= 500 && !self.fired;
        let view = View {
            bound: self.bound,
            color: self.effective_color(),
            router_online: self.bound && self.core.router_online(now),
            selected: self.core.selected(),
            bound_at_ms: self.bound_at_ms,
        };
        let key = state_key(&view, holding);
        if key != self.led_key {
            self.led_key = key;
            self.led_changed_ms = now;
        }
        let mut color = compute_led(&view, now, holding);
        if now.wrapping_sub(self.led_changed_ms) >= 30000 {
            color = quarter(color);
        }
        if color != self.led_shown {
            hw::led_set(color.0, color.1, color.2);
            self.led_shown = color;
        }
    }

    fn handle_event(&mut self, event: &hal::hal_event_t) {
        match event.type_ {
            EV_RADIO_RX => self.on_radio(event),
            EV_RADIO_SENT => {
                if !event.delivered {
                    self.status_lost += 1;
                }
            }
            EV_USB_STATE => {}
            EV_BIND => {
                let mut request = BindRequest {
                    router_mac: event.bind.router_mac,
                    channel: event.bind.channel,
                    slot: event.bind.slot,
                    key: event.bind.key,
                    router_epoch: event.bind.router_epoch,
                };
                self.bind(request, "usb");
                wipe(&mut request.key);
            }
            EV_UNBIND => self.unbind("usb"),
            EV_COMMAND => {
                let line = unsafe { CStr::from_ptr(event.text.as_ptr()) }
                    .to_string_lossy()
                    .into_owned();
                self.handle_command(&line);
            }
            _ => {}
        }
    }

    fn run(&mut self) -> ! {
        loop {
            let now = hw::now_ms();
            let mut wait = self.core.next_deadline_ms(now);
            if self.usb_backlog() && hw::usb_mounted() && !hw::usb_suspended() {
                wait = 1;
            }
            if wait > 10 {
                wait = 10; // LED / button cadence
            }
            let mut event = zero_event();
            if hw::event_wait(&mut event, wait) {
                self.handle_event(&event);
                for _ in 0..16 {
                    let mut extra = zero_event();
                    if !hw::event_wait(&mut extra, 0) {
                        break;
                    }
                    self.handle_event(&extra);
                }
            }
            let t = hw::now_ms();
            self.core.tick(t);
            self.flush_usb(t);
            self.update_power(t);
            self.send_status(t);
            self.update_led(t);

            let online = self.bound && self.core.router_online(t);
            if online != self.was_online {
                self.was_online = online;
                self.emit_event(if online { "router_online" } else { "router_offline" });
            }
            let selected = self.core.selected();
            if selected != self.was_selected {
                self.was_selected = selected;
                self.emit_event(if selected { "selected" } else { "deselected" });
            }
        }
    }

    fn console_line(&self, line: &str) {
        if let Ok(c) = CString::new(line) {
            hw::usb_console_line(&c);
        }
    }

    fn emit_event(&mut self, name: &str) {
        self.emit_event_fields(name, "");
    }

    fn emit_event_fields(&mut self, name: &str, fields: &str) {
        let seq = self.event_seq;
        let line = format!(
            "{{\"evt\":\"{}\",\"seq\":{},\"t\":{}{}}}",
            name,
            seq,
            hw::now_ms(),
            fields
        );
        self.events.push_back((seq, line.clone()));
        if self.events.len() > EVENT_RING {
            self.events.pop_front();
        }
        self.event_seq = seq + 1;
        self.console_line(&format!("@{}", line));
    }

    fn events_json(&self, since: u32) -> String {
        let oldest = if self.event_seq > EVENT_RING as u32 {
            self.event_seq - EVENT_RING as u32
        } else {
            1
        };
        let since = since.max(oldest).min(self.event_seq);
        let mut out = format!("{{\"oldest\":{},\"events\":[", oldest);
        let mut next = since;
        let mut first = true;
        for (seq, line) in self.events.iter() {
            if *seq < since {
                continue;
            }
            if out.len() + line.len() + 64 >= 3500 {
                break;
            }
            if !first {
                out.push(',');
            }
            out.push_str(line);
            first = false;
            next = *seq + 1;
        }
        out.push_str(&format!("],\"next\":{}}}", next));
        out
    }

    fn reports_json(&self, since: u32) -> String {
        let oldest = if self.report_seq > REPORT_RING as u32 {
            self.report_seq - REPORT_RING as u32
        } else {
            1
        };
        let since = since.max(oldest).min(self.report_seq);
        let mut out = format!("{{\"oldest\":{},\"reports\":[", oldest);
        let mut next = since;
        let mut first = true;
        for entry in self.reports.iter() {
            if entry.seq < since {
                continue;
            }
            if out.len() + 96 >= 3500 {
                break;
            }
            if !first {
                out.push(',');
            }
            let kind = entry.kind as char;
            let len = match entry.kind {
                b'k' => 8,
                b'm' => 7,
                _ => 2,
            };
            out.push_str(&format!(
                "{{\"seq\":{},\"t\":{},\"kind\":\"{}\",\"data\":\"",
                entry.seq, entry.t_ms, kind
            ));
            for byte in &entry.data[..len] {
                out.push_str(&format!("{:02x}", byte));
            }
            out.push_str("\"}");
            first = false;
            next = entry.seq + 1;
        }
        out.push_str(&format!("],\"next\":{}}}", next));
        out
    }

    fn reply_ok(&self, id: u32, result: &str) {
        let result = if result.is_empty() { "{}" } else { result };
        let line = format!("@{{\"id\":{},\"ok\":true,\"result\":{}}}", id, result);
        self.console_line(&line);
    }

    fn reply_error(&self, id: u32, error: &str) {
        let escaped = error.replace('\\', "\\\\").replace('"', "\\\"");
        let line = format!("@{{\"id\":{},\"ok\":false,\"error\":\"{}\"}}", id, escaped);
        self.console_line(&line);
    }

    fn hello_json(&self) -> String {
        let mut out = format!(
            "{{\"role\":\"receiver\",\"fw\":\"{}\",\"build\":\"rust\",\"uptime_ms\":{},\"protocol\":1,\"mac\":\"{}\",\"bound\":{}",
            fw_version(),
            hw::now_ms(),
            mac_colon(&self.mac),
            self.bound
        );
        if self.bound {
            out.push_str(&format!(",\"slot\":{}", self.binding.slot as u32 + 1));
        }
        out.push('}');
        out
    }

    fn state_json(&self) -> String {
        let now = hw::now_ms();
        let mut out = format!(
            "{{\"fw\":\"{}\",\"uptime_ms\":{},\"mac\":\"{}\",\"bound\":{}",
            fw_version(),
            now,
            mac_colon(&self.mac),
            self.bound
        );
        if self.bound {
            out.push_str(&format!(
                ",\"slot\":{},\"router\":\"{}\",\"channel\":{}",
                self.binding.slot as u32 + 1,
                mac_colon(&self.binding.router_mac),
                self.binding.channel
            ));
        }
        out.push_str(&format!(
            ",\"epoch\":{},\"router_online\":{},\"selected\":{},\"rssi\":{}",
            hw::counter_epoch(),
            self.bound && self.core.router_online(now),
            self.core.selected(),
            self.rssi
        ));
        out.push_str(&format!(
            ",\"usb\":{{\"mounted\":{},\"suspended\":{},\"remote_wakeup\":{},\"leds\":{},\"boot_mouse\":{}}}",
            hw::usb_mounted(),
            hw::usb_suspended(),
            hw::usb_remote_wakeup_allowed(),
            hw::usb_leds(),
            hw::usb_mouse_limit() == 127
        ));
        out.push_str(&format!(
            ",\"stats\":{{\"frames\":{},\"stale\":{},\"auth_failures\":{},\"replays\":{},\"foreign\":{},\"unbound_frames\":{},\"hold_releases\":{},\"status_sent\":{},\"status_lost\":{},\"usb_reports\":{},\"wakeups\":{},\"queue_drops\":{}}}",
            self.frames,
            self.stale,
            self.auth_failures,
            self.replays,
            self.foreign,
            self.unbound_frames,
            self.core.hold_releases(),
            self.status_sent,
            self.status_lost,
            self.usb_reports,
            self.wakeups,
            hw::event_drops()
        ));
        let dozed = self.doze_total_ms
            + if self.dozing {
                now.wrapping_sub(self.doze_since_ms) as u64
            } else {
                0
            };
        let doze_pct = if now > 0 { (dozed * 100 / now as u64) as u32 } else { 0 };
        out.push_str(&format!(
            ",\"power\":{{\"mode\":\"{}\",\"dozing\":{},\"doze_pct\":{},\"doze_entries\":{},\"cpu_mhz\":80,\"tx_dbm\":{}",
            if self.power_eco { "eco" } else { "full" },
            self.dozing,
            doze_pct,
            self.doze_entries,
            self.tx_dbm
        ));
        let temp = hw::temp_celsius();
        if temp != -128 {
            out.push_str(&format!(",\"temp_c\":{}", temp));
        }
        out.push_str("}}");
        out
    }

    fn handle_command(&mut self, line: &str) {
        let mut id = 0u32;
        let mut args: Vec<&str> = Vec::new();
        for token in line.split_whitespace() {
            if args.is_empty()
                && id == 0
                && token
                    .as_bytes()
                    .first()
                    .map(|b| b.is_ascii_digit())
                    .unwrap_or(false)
            {
                id = token.parse().unwrap_or(0);
                continue;
            }
            args.push(token);
        }
        let Some(command) = args.first().copied() else {
            return;
        };
        match command {
            "hello" => {
                let result = self.hello_json();
                self.reply_ok(id, &result);
            }
            "state" => {
                let result = self.state_json();
                self.reply_ok(id, &result);
            }
            "events" => {
                let since = args.get(1).and_then(|value| value.parse().ok()).unwrap_or(0);
                let result = self.events_json(since);
                self.reply_ok(id, &result);
            }
            "reports" => {
                let since = args.get(1).and_then(|value| value.parse().ok()).unwrap_or(0);
                let result = self.reports_json(since);
                self.reply_ok(id, &result);
            }
            "bind" => {
                if args.len() < 2 {
                    self.reply_error(id, "bind HEX");
                    return;
                }
                match parse_hex_bind(args[1]) {
                    Some(mut request) => {
                        self.bind(request, "console");
                        wipe(&mut request.key);
                        if self.bound {
                            self.reply_ok(id, "");
                        } else {
                            self.reply_error(id, "bind failed");
                        }
                    }
                    None => self.reply_error(id, "bind HEX (from the router's 'receiver issue')"),
                }
            }
            "unbind" => {
                self.unbind("console");
                self.reply_ok(id, "");
            }
            "config" => {
                if args.len() >= 3 && args[1] == "led_order" {
                    let rgb = match args[2] {
                        "rgb" => true,
                        "grb" => false,
                        _ => {
                            self.reply_error(id, "config led_order rgb|grb");
                            return;
                        }
                    };
                    hw::led_set_rgb_order(rgb);
                    self.reply_ok(id, "");
                } else if args.len() >= 3 && args[1] == "power" {
                    let eco = match args[2] {
                        "eco" => true,
                        "full" => false,
                        _ => {
                            self.reply_error(id, "config power eco|full");
                            return;
                        }
                    };
                    self.power_eco = eco;
                    let _ = hw::nvs_set_u8(NS, KEY_POWER_ECO, if eco { 1 } else { 0 });
                    self.update_power(hw::now_ms());
                    self.reply_ok(id, "");
                } else {
                    self.reply_error(id, "config led_order rgb|grb | config power eco|full");
                }
            }
            "reboot" => {
                self.reply_ok(id, "");
                std::thread::sleep(Duration::from_millis(50));
                unsafe { esp_idf_svc::sys::esp_restart() };
            }
            "bootloader" => {
                self.reply_ok(id, "");
                std::thread::sleep(Duration::from_millis(50));
                hw::usb_reboot_download();
            }
            "help" => self.reply_ok(
                id,
                "\"hello | state | events [since] | reports [since] | bind HEX | unbind | config led_order rgb|grb | config power eco|full | bootloader | reboot\"",
            ),
            _ => self.reply_error(id, "unknown command; try help"),
        }
    }
}

fn main() {
    esp_idf_svc::sys::link_patches();
    esp_idf_svc::log::EspLogger::initialize_default();

    hw::event_init();
    let mut app = App::new();
    app.init();

    let serial = mac_plain(&app.mac);
    if let Ok(serial) = CString::new(serial) {
        let err = hw::usb_init(&serial);
        if err != 0 {
            log::error!("USB init failed: {}", err);
        }
    }
    if hw::led_init() != 0 {
        log::warn!("status LED unavailable");
    }
    app.led_last_ms = hw::now_ms();
    let reset_reason = unsafe { esp_idf_svc::sys::esp_reset_reason() } as i32;
    let boot_fields = format!(
        ",\"fw\":\"{}\",\"epoch\":{},\"bound\":{},\"reset_reason\":{}",
        fw_version(),
        hw::counter_epoch(),
        app.bound,
        reset_reason
    );
    app.emit_event_fields("boot", &boot_fields);

    // Run the loop on the app_main task. `std::thread::spawn` asserts in its
    // spawn-hook TLS allocation on this ESP-IDF/Rust combination.
    app.run();
}
