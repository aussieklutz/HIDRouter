#include "router_core/dongle_protocol.hpp"

#include <cstring>

namespace router::dongle {

namespace {

constexpr uint8_t kMagic0 = 'H';
constexpr uint8_t kMagic1 = 'R';
constexpr uint8_t kIdentityMagic = 'I';
constexpr uint8_t kBindMagic = 'B';
constexpr uint8_t kUnbindMagic = 'U';

void put_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}

void put_u32(uint8_t* p, uint32_t v) {
    put_u16(p, static_cast<uint16_t>(v));
    put_u16(p + 2, static_cast<uint16_t>(v >> 16));
}

uint16_t get_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t get_u32(const uint8_t* p) {
    return get_u16(p) | (static_cast<uint32_t>(get_u16(p + 2)) << 16);
}

bool valid_direction(uint8_t d) {
    return d == static_cast<uint8_t>(Direction::kToReceiver) || d == static_cast<uint8_t>(Direction::kToRouter);
}

}  // namespace

void encode_header(const Header& header, uint8_t out[kHeaderSize]) {
    out[0] = kMagic0;
    out[1] = kMagic1;
    out[2] = kProtocolVersion;
    out[3] = static_cast<uint8_t>(header.direction);
    put_u32(out + 4, header.epoch);
    put_u32(out + 8, header.counter);
}

bool decode_header(const uint8_t* frame, size_t len, Header* out) {
    if (len < kHeaderSize + kTagSize + 1 || len > kMaxFrame) {
        return false;
    }
    if (frame[0] != kMagic0 || frame[1] != kMagic1 || frame[2] != kProtocolVersion || !valid_direction(frame[3])) {
        return false;
    }
    out->direction = static_cast<Direction>(frame[3]);
    out->epoch = get_u32(frame + 4);
    out->counter = get_u32(frame + 8);
    return true;
}

void make_nonce(const Header& header, uint8_t out[kNonceSize]) {
    std::memset(out, 0, kNonceSize);
    out[0] = static_cast<uint8_t>(header.direction);
    put_u32(out + 1, header.epoch);
    put_u32(out + 5, header.counter);
}

bool message_type(const uint8_t* msg, size_t len, MessageType* out) {
    if (len < 1) {
        return false;
    }
    switch (msg[0]) {
        case static_cast<uint8_t>(MessageType::kState):
        case static_cast<uint8_t>(MessageType::kUnbind):
        case static_cast<uint8_t>(MessageType::kStatus):
            *out = static_cast<MessageType>(msg[0]);
            return true;
        default:
            return false;
    }
}

size_t encode_state(const StateMessage& s, uint8_t* out, size_t cap) {
    if (cap < kStateSize) {
        return 0;
    }
    out[0] = static_cast<uint8_t>(MessageType::kState);
    out[1] = s.selected ? 0x01 : 0x00;
    out[2] = s.keyboard.modifiers;
    std::memcpy(out + 3, s.keyboard.keys.data(), kMaxKeys);
    out[9] = s.buttons;
    put_u16(out + 10, s.consumer);
    put_u16(out + 12, static_cast<uint16_t>(s.dx));
    put_u16(out + 14, static_cast<uint16_t>(s.dy));
    out[16] = static_cast<uint8_t>(s.wheel);
    out[17] = static_cast<uint8_t>(s.pan);
    put_u32(out + 18, s.echo_epoch);
    out[22] = s.slot;
    out[23] = s.color;
    out[24] = s.tx_dbm;
    return kStateSize;
}

bool decode_state(const uint8_t* msg, size_t len, StateMessage* out) {
    if (len < kStateSize || msg[0] != static_cast<uint8_t>(MessageType::kState)) {
        return false;
    }
    StateMessage s;
    s.selected = (msg[1] & 0x01) != 0;
    s.keyboard.modifiers = msg[2];
    std::memcpy(s.keyboard.keys.data(), msg + 3, kMaxKeys);
    s.buttons = msg[9] & 0x1F;
    s.consumer = get_u16(msg + 10);
    s.dx = static_cast<int16_t>(get_u16(msg + 12));
    s.dy = static_cast<int16_t>(get_u16(msg + 14));
    s.wheel = static_cast<int8_t>(msg[16]);
    s.pan = static_cast<int8_t>(msg[17]);
    s.echo_epoch = get_u32(msg + 18);
    s.slot = msg[22];
    s.color = msg[23];
    s.tx_dbm = msg[24];
    *out = s;
    return true;
}

size_t encode_unbind(uint8_t* out, size_t cap) {
    if (cap < 1) {
        return 0;
    }
    out[0] = static_cast<uint8_t>(MessageType::kUnbind);
    return 1;
}

size_t encode_status(const StatusMessage& s, uint8_t* out, size_t cap) {
    if (cap < kStatusSize) {
        return 0;
    }
    out[0] = static_cast<uint8_t>(MessageType::kStatus);
    out[1] = s.leds;
    out[2] = static_cast<uint8_t>((s.usb_mounted ? 0x01 : 0) | (s.usb_suspended ? 0x02 : 0) |
                                  (s.remote_wakeup ? 0x04 : 0) | (s.dozing ? 0x08 : 0));
    put_u16(out + 3, s.hold_releases);
    out[5] = s.fw_major;
    out[6] = s.fw_minor;
    put_u32(out + 7, s.echo_epoch);
    out[11] = static_cast<uint8_t>(s.temp_c);
    out[12] = s.tx_dbm;
    return kStatusSize;
}

bool decode_status(const uint8_t* msg, size_t len, StatusMessage* out) {
    if (len < kStatusSize || msg[0] != static_cast<uint8_t>(MessageType::kStatus)) {
        return false;
    }
    StatusMessage s;
    s.leds = msg[1];
    s.usb_mounted = (msg[2] & 0x01) != 0;
    s.usb_suspended = (msg[2] & 0x02) != 0;
    s.remote_wakeup = (msg[2] & 0x04) != 0;
    s.dozing = (msg[2] & 0x08) != 0;
    s.hold_releases = get_u16(msg + 3);
    s.fw_major = msg[5];
    s.fw_minor = msg[6];
    s.echo_epoch = get_u32(msg + 7);
    s.temp_c = static_cast<int8_t>(msg[11]);
    s.tx_dbm = msg[12];
    *out = s;
    return true;
}

// ---- provisioning reports ------------------------------------------------------

size_t encode_identity(const Identity& id, uint8_t* out, size_t cap) {
    if (cap < kIdentityReportSize) {
        return 0;
    }
    std::memset(out, 0, kIdentityReportSize);
    out[0] = kMagic0;
    out[1] = kMagic1;
    out[2] = kIdentityMagic;
    out[3] = kProtocolVersion;
    std::memcpy(out + 4, id.mac, 6);
    out[10] = id.fw_major;
    out[11] = id.fw_minor;
    out[12] = id.bound ? 1 : 0;
    std::memcpy(out + 13, id.router_mac, 6);
    out[19] = id.slot;
    out[20] = id.channel;
    return kIdentityReportSize;
}

bool decode_identity(const uint8_t* data, size_t len, Identity* out) {
    if (len < kIdentityReportSize || data[0] != kMagic0 || data[1] != kMagic1 || data[2] != kIdentityMagic ||
        data[3] != kProtocolVersion) {
        return false;
    }
    Identity id;
    std::memcpy(id.mac, data + 4, 6);
    id.fw_major = data[10];
    id.fw_minor = data[11];
    id.bound = data[12] != 0;
    std::memcpy(id.router_mac, data + 13, 6);
    id.slot = data[19];
    id.channel = data[20];
    *out = id;
    return true;
}

size_t encode_bind(const BindRequest& b, uint8_t* out, size_t cap) {
    if (cap < kBindReportSize) {
        return 0;
    }
    std::memset(out, 0, kBindReportSize);
    out[0] = kMagic0;
    out[1] = kMagic1;
    out[2] = kBindMagic;
    out[3] = kProtocolVersion;
    std::memcpy(out + 4, b.router_mac, 6);
    out[10] = b.channel;
    out[11] = b.slot;
    std::memcpy(out + 12, b.key, kKeySize);
    put_u32(out + 28, b.router_epoch);
    return kBindReportSize;
}

bool decode_bind(const uint8_t* data, size_t len, BindRequest* out) {
    if (len < kBindReportSize || data[0] != kMagic0 || data[1] != kMagic1 || data[2] != kBindMagic ||
        data[3] != kProtocolVersion) {
        return false;
    }
    BindRequest b;
    std::memcpy(b.router_mac, data + 4, 6);
    b.channel = data[10];
    b.slot = data[11];
    std::memcpy(b.key, data + 12, kKeySize);
    b.router_epoch = get_u32(data + 28);
    if (b.channel < 1 || b.channel > 13 || b.slot >= kSlotCount) {
        return false;
    }
    *out = b;
    return true;
}

size_t encode_unbind_request(uint8_t* out, size_t cap) {
    if (cap < kUnbindReportSize) {
        return 0;
    }
    out[0] = kMagic0;
    out[1] = kMagic1;
    out[2] = kUnbindMagic;
    out[3] = kProtocolVersion;
    return kUnbindReportSize;
}

bool decode_unbind_request(const uint8_t* data, size_t len) {
    return len >= kUnbindReportSize && data[0] == kMagic0 && data[1] == kMagic1 && data[2] == kUnbindMagic &&
           data[3] == kProtocolVersion;
}

}  // namespace router::dongle
