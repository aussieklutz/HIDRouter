//! Wire formats (port of `router_core/dongle_protocol.{hpp,cpp}`).

use crate::hid::KeyboardState;
use crate::SLOT_COUNT;

pub const PROTOCOL_VERSION: u8 = 1;
pub const KEY_SIZE: usize = 16;
pub const HEADER_SIZE: usize = 12;
pub const TAG_SIZE: usize = 16;
pub const NONCE_SIZE: usize = 13;
pub const MAX_MESSAGE: usize = 32;
pub const MAX_FRAME: usize = HEADER_SIZE + MAX_MESSAGE + TAG_SIZE;

const MAGIC0: u8 = b'H';
const MAGIC1: u8 = b'R';
const IDENTITY_MAGIC: u8 = b'I';
const BIND_MAGIC: u8 = b'B';
const UNBIND_MAGIC: u8 = b'U';

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Direction {
    ToReceiver = 0x01,
    ToRouter = 0x02,
}

impl Direction {
    fn from_u8(v: u8) -> Option<Self> {
        match v {
            0x01 => Some(Direction::ToReceiver),
            0x02 => Some(Direction::ToRouter),
            _ => None,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Header {
    pub direction: u8,
    pub epoch: u32,
    pub counter: u32,
}

impl Header {
    pub fn new(direction: Direction, epoch: u32, counter: u32) -> Self {
        Self {
            direction: direction as u8,
            epoch,
            counter,
        }
    }

    pub fn dir(&self) -> Option<Direction> {
        Direction::from_u8(self.direction)
    }
}

pub fn encode_header(header: &Header) -> [u8; HEADER_SIZE] {
    let mut out = [0u8; HEADER_SIZE];
    out[0] = MAGIC0;
    out[1] = MAGIC1;
    out[2] = PROTOCOL_VERSION;
    out[3] = header.direction;
    out[4..8].copy_from_slice(&header.epoch.to_le_bytes());
    out[8..12].copy_from_slice(&header.counter.to_le_bytes());
    out
}

pub fn decode_header(frame: &[u8]) -> Option<Header> {
    if frame.len() < HEADER_SIZE + TAG_SIZE + 1 || frame.len() > MAX_FRAME {
        return None;
    }
    if frame[0] != MAGIC0 || frame[1] != MAGIC1 || frame[2] != PROTOCOL_VERSION {
        return None;
    }
    let direction = Direction::from_u8(frame[3])?;
    let epoch = u32::from_le_bytes([frame[4], frame[5], frame[6], frame[7]]);
    let counter = u32::from_le_bytes([frame[8], frame[9], frame[10], frame[11]]);
    Some(Header {
        direction: direction as u8,
        epoch,
        counter,
    })
}

pub fn make_nonce(header: &Header) -> [u8; NONCE_SIZE] {
    let mut out = [0u8; NONCE_SIZE];
    out[0] = header.direction;
    out[1..5].copy_from_slice(&header.epoch.to_le_bytes());
    out[5..9].copy_from_slice(&header.counter.to_le_bytes());
    out
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum MessageType {
    State = 0x01,
    Unbind = 0x02,
    Status = 0x81,
}

pub fn message_type(msg: &[u8]) -> Option<MessageType> {
    match msg.first()? {
        0x01 => Some(MessageType::State),
        0x02 => Some(MessageType::Unbind),
        0x81 => Some(MessageType::Status),
        _ => None,
    }
}

/// Receiver transmit power, chosen per receiver on the router.
pub const TX_LEVEL_COUNT: u8 = 3;
pub const TX_LEVEL_DEFAULT: u8 = 1;
pub const TX_LEVEL_DBM: [u8; TX_LEVEL_COUNT as usize] = [9, 12, 15];
pub const TX_LEVEL_NAMES: [&str; TX_LEVEL_COUNT as usize] = ["low", "default", "high"];
pub const NO_TEMPERATURE: i8 = -128;

pub fn tx_level_name(level: u8) -> &'static str {
    TX_LEVEL_NAMES
        .get(level as usize)
        .copied()
        .unwrap_or("default")
}

pub fn parse_tx_level(name: &str) -> Option<u8> {
    TX_LEVEL_NAMES
        .iter()
        .position(|&n| n == name)
        .map(|i| i as u8)
}

/// The receiver's whole output state. Keyboard, buttons and consumer are
/// absolute, so a lost frame is healed by the next one. Motion is a delta.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StateMessage {
    pub selected: bool,
    pub keyboard: KeyboardState,
    pub buttons: u8,
    pub consumer: u16,
    pub dx: i16,
    pub dy: i16,
    pub wheel: i8,
    pub pan: i8,
    pub echo_epoch: u32,
    pub slot: u8,
    pub color: u8,
    pub tx_dbm: u8,
}

impl StateMessage {
    pub fn held(&self) -> bool {
        !self.keyboard.empty() || self.buttons != 0 || self.consumer != 0
    }

    pub fn has_motion(&self) -> bool {
        self.dx != 0 || self.dy != 0 || self.wheel != 0 || self.pan != 0
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StatusMessage {
    pub leds: u8,
    pub usb_mounted: bool,
    pub usb_suspended: bool,
    pub remote_wakeup: bool,
    pub dozing: bool,
    pub hold_releases: u16,
    pub fw_major: u8,
    pub fw_minor: u8,
    pub echo_epoch: u32,
    pub temp_c: i8,
    pub tx_dbm: u8,
}

impl Default for StatusMessage {
    fn default() -> Self {
        Self {
            leds: 0,
            usb_mounted: false,
            usb_suspended: false,
            remote_wakeup: false,
            dozing: false,
            hold_releases: 0,
            fw_major: 0,
            fw_minor: 0,
            echo_epoch: 0,
            temp_c: NO_TEMPERATURE,
            tx_dbm: 0,
        }
    }
}

pub const STATE_SIZE: usize = 25;
pub const STATUS_SIZE: usize = 13;

pub fn encode_state(s: &StateMessage) -> [u8; STATE_SIZE] {
    let mut out = [0u8; STATE_SIZE];
    out[0] = MessageType::State as u8;
    out[1] = if s.selected { 0x01 } else { 0x00 };
    out[2] = s.keyboard.modifiers;
    out[3..9].copy_from_slice(&s.keyboard.keys);
    out[9] = s.buttons;
    out[10..12].copy_from_slice(&s.consumer.to_le_bytes());
    out[12..14].copy_from_slice(&(s.dx as u16).to_le_bytes());
    out[14..16].copy_from_slice(&(s.dy as u16).to_le_bytes());
    out[16] = s.wheel as u8;
    out[17] = s.pan as u8;
    out[18..22].copy_from_slice(&s.echo_epoch.to_le_bytes());
    out[22] = s.slot;
    out[23] = s.color;
    out[24] = s.tx_dbm;
    out
}

pub fn decode_state(msg: &[u8]) -> Option<StateMessage> {
    if msg.len() < STATE_SIZE || msg[0] != MessageType::State as u8 {
        return None;
    }
    let mut keyboard = KeyboardState::default();
    keyboard.modifiers = msg[2];
    keyboard.keys.copy_from_slice(&msg[3..9]);
    Some(StateMessage {
        selected: (msg[1] & 0x01) != 0,
        keyboard,
        buttons: msg[9] & 0x1F,
        consumer: u16::from_le_bytes([msg[10], msg[11]]),
        dx: i16::from_le_bytes([msg[12], msg[13]]),
        dy: i16::from_le_bytes([msg[14], msg[15]]),
        wheel: msg[16] as i8,
        pan: msg[17] as i8,
        echo_epoch: u32::from_le_bytes([msg[18], msg[19], msg[20], msg[21]]),
        slot: msg[22],
        color: msg[23],
        tx_dbm: msg[24],
    })
}

pub fn encode_unbind() -> [u8; 1] {
    [MessageType::Unbind as u8]
}

pub fn encode_status(s: &StatusMessage) -> [u8; STATUS_SIZE] {
    let mut out = [0u8; STATUS_SIZE];
    out[0] = MessageType::Status as u8;
    out[1] = s.leds;
    out[2] = (s.usb_mounted as u8)
        | ((s.usb_suspended as u8) << 1)
        | ((s.remote_wakeup as u8) << 2)
        | ((s.dozing as u8) << 3);
    out[3..5].copy_from_slice(&s.hold_releases.to_le_bytes());
    out[5] = s.fw_major;
    out[6] = s.fw_minor;
    out[7..11].copy_from_slice(&s.echo_epoch.to_le_bytes());
    out[11] = s.temp_c as u8;
    out[12] = s.tx_dbm;
    out
}

pub fn decode_status(msg: &[u8]) -> Option<StatusMessage> {
    if msg.len() < STATUS_SIZE || msg[0] != MessageType::Status as u8 {
        return None;
    }
    let flags = msg[2];
    Some(StatusMessage {
        leds: msg[1],
        usb_mounted: (flags & 0x01) != 0,
        usb_suspended: (flags & 0x02) != 0,
        remote_wakeup: (flags & 0x04) != 0,
        dozing: (flags & 0x08) != 0,
        hold_releases: u16::from_le_bytes([msg[3], msg[4]]),
        fw_major: msg[5],
        fw_minor: msg[6],
        echo_epoch: u32::from_le_bytes([msg[7], msg[8], msg[9], msg[10]]),
        temp_c: msg[11] as i8,
        tx_dbm: msg[12],
    })
}

// ---- USB provisioning ---------------------------------------------------------

pub const RECEIVER_VID: u16 = 0x303A; // Espressif
pub const RECEIVER_PID: u16 = 0x8352;
pub const CONFIG_INTERFACE: u8 = 1;
pub const CONFIG_USAGE_PAGE: u16 = 0xFF48;
pub const IDENTITY_REPORT_ID: u8 = 3;
pub const BIND_REPORT_ID: u8 = 4;
pub const UNBIND_REPORT_ID: u8 = 5;
pub const IDENTITY_REPORT_SIZE: usize = 24;
pub const BIND_REPORT_SIZE: usize = 36;
pub const UNBIND_REPORT_SIZE: usize = 4;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Identity {
    pub mac: [u8; 6],
    pub fw_major: u8,
    pub fw_minor: u8,
    pub bound: bool,
    pub router_mac: [u8; 6],
    pub slot: u8,
    pub channel: u8,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BindRequest {
    pub router_mac: [u8; 6],
    pub channel: u8,
    pub slot: u8,
    pub key: [u8; KEY_SIZE],
    pub router_epoch: u32,
}

impl Default for BindRequest {
    fn default() -> Self {
        Self {
            router_mac: [0; 6],
            channel: 1,
            slot: 0,
            key: [0; KEY_SIZE],
            router_epoch: 0,
        }
    }
}

pub fn encode_identity(id: &Identity) -> [u8; IDENTITY_REPORT_SIZE] {
    let mut out = [0u8; IDENTITY_REPORT_SIZE];
    out[0] = MAGIC0;
    out[1] = MAGIC1;
    out[2] = IDENTITY_MAGIC;
    out[3] = PROTOCOL_VERSION;
    out[4..10].copy_from_slice(&id.mac);
    out[10] = id.fw_major;
    out[11] = id.fw_minor;
    out[12] = if id.bound { 1 } else { 0 };
    out[13..19].copy_from_slice(&id.router_mac);
    out[19] = id.slot;
    out[20] = id.channel;
    out
}

pub fn decode_identity(data: &[u8]) -> Option<Identity> {
    if data.len() < IDENTITY_REPORT_SIZE
        || data[0] != MAGIC0
        || data[1] != MAGIC1
        || data[2] != IDENTITY_MAGIC
        || data[3] != PROTOCOL_VERSION
    {
        return None;
    }
    let mut mac = [0u8; 6];
    mac.copy_from_slice(&data[4..10]);
    let mut router_mac = [0u8; 6];
    router_mac.copy_from_slice(&data[13..19]);
    Some(Identity {
        mac,
        fw_major: data[10],
        fw_minor: data[11],
        bound: data[12] != 0,
        router_mac,
        slot: data[19],
        channel: data[20],
    })
}

pub fn encode_bind(b: &BindRequest) -> [u8; BIND_REPORT_SIZE] {
    let mut out = [0u8; BIND_REPORT_SIZE];
    out[0] = MAGIC0;
    out[1] = MAGIC1;
    out[2] = BIND_MAGIC;
    out[3] = PROTOCOL_VERSION;
    out[4..10].copy_from_slice(&b.router_mac);
    out[10] = b.channel;
    out[11] = b.slot;
    out[12..28].copy_from_slice(&b.key);
    out[28..32].copy_from_slice(&b.router_epoch.to_le_bytes());
    out
}

pub fn decode_bind(data: &[u8]) -> Option<BindRequest> {
    if data.len() < BIND_REPORT_SIZE
        || data[0] != MAGIC0
        || data[1] != MAGIC1
        || data[2] != BIND_MAGIC
        || data[3] != PROTOCOL_VERSION
    {
        return None;
    }
    let mut router_mac = [0u8; 6];
    router_mac.copy_from_slice(&data[4..10]);
    let mut key = [0u8; KEY_SIZE];
    key.copy_from_slice(&data[12..28]);
    let channel = data[10];
    let slot = data[11];
    if !(1..=13).contains(&channel) || slot as usize >= SLOT_COUNT {
        return None;
    }
    Some(BindRequest {
        router_mac,
        channel,
        slot,
        key,
        router_epoch: u32::from_le_bytes([data[28], data[29], data[30], data[31]]),
    })
}

pub fn encode_unbind_request() -> [u8; UNBIND_REPORT_SIZE] {
    [MAGIC0, MAGIC1, UNBIND_MAGIC, PROTOCOL_VERSION]
}

pub fn decode_unbind_request(data: &[u8]) -> bool {
    data.len() >= UNBIND_REPORT_SIZE
        && data[0] == MAGIC0
        && data[1] == MAGIC1
        && data[2] == UNBIND_MAGIC
        && data[3] == PROTOCOL_VERSION
}

/// Accepts strictly increasing `(epoch, counter)`. Duplicates (the radio
/// retransmits when an ACK is lost) and replays are both rejected. Call
/// `would_accept` before decrypting and `commit` only after the tag verified,
/// so forged frames cannot move the window.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ReplayGuard {
    epoch: u32,
    counter: u32,
}

impl ReplayGuard {
    pub fn reset(&mut self, min_epoch: u32) {
        self.epoch = min_epoch;
        self.counter = 0;
    }

    pub fn would_accept(&self, epoch: u32, counter: u32) -> bool {
        epoch > self.epoch || (epoch == self.epoch && counter > self.counter)
    }

    pub fn commit(&mut self, epoch: u32, counter: u32) {
        self.epoch = epoch;
        self.counter = counter;
    }

    pub fn epoch(&self) -> u32 {
        self.epoch
    }
}
