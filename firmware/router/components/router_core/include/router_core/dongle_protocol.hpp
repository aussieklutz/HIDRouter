#pragma once

#include <cstddef>
#include <cstdint>

#include "router_core/hid_types.hpp"

// Router <-> receiver link (ESP-NOW). Framing, message layouts and replay
// rules only; the AES-CCM sealing itself lives in common/components/dongle_radio.
//
// Frame on air:
//   header, 12 bytes, authenticated but not encrypted:
//     'H' 'R' version direction epoch(u32 LE) counter(u32 LE)
//   one encrypted message
//   16-byte CCM tag
//
// The CCM nonce is direction | epoch | counter | 0 0 0 0. Each receiver has its
// own key, and each side never reuses (epoch, counter): the epoch is a boot
// counter persisted before the first frame of a boot, and the counter starts at
// 1 every boot.
//
// Freshness: every message echoes the peer's current epoch, and content is only
// acted on when the echo matches the receiving side's own epoch. A receiver is
// power-cycled whenever its computer reboots, which empties its replay window;
// without the echo, frames recorded earlier could be replayed as keystrokes.
// The first frames after a boot carry a stale echo and only teach the epoch.
namespace router::dongle {

constexpr uint8_t kProtocolVersion = 1;
constexpr size_t kKeySize = 16;
constexpr size_t kHeaderSize = 12;
constexpr size_t kTagSize = 16;
constexpr size_t kNonceSize = 13;
constexpr size_t kMaxMessage = 32;
constexpr size_t kMaxFrame = kHeaderSize + kMaxMessage + kTagSize;

enum class Direction : uint8_t { kToReceiver = 0x01, kToRouter = 0x02 };

struct Header {
    Direction direction = Direction::kToReceiver;
    uint32_t epoch = 0;
    uint32_t counter = 0;
};

void encode_header(const Header& header, uint8_t out[kHeaderSize]);
bool decode_header(const uint8_t* frame, size_t len, Header* out);
void make_nonce(const Header& header, uint8_t out[kNonceSize]);

enum class MessageType : uint8_t {
    kState = 0x01,   // router -> receiver
    kUnbind = 0x02,  // router -> receiver: forget the key
    kStatus = 0x81,  // receiver -> router
};

// The receiver's whole output state. Keyboard, buttons and consumer are
// absolute, so a lost frame is healed by the next one. Motion is a delta.
// Receiver transmit power, chosen per receiver on the router.
constexpr uint8_t kTxLevelCount = 3;
constexpr uint8_t kTxLevelDefault = 1;
constexpr uint8_t kTxLevelDbm[kTxLevelCount] = {9, 12, 15};
constexpr const char* kTxLevelNames[kTxLevelCount] = {"low", "default", "high"};
constexpr int8_t kNoTemperature = -128;

inline const char* tx_level_name(uint8_t level) {
    return level < kTxLevelCount ? kTxLevelNames[level] : "default";
}

inline bool parse_tx_level(const char* name, uint8_t* out) {
    for (uint8_t i = 0; i < kTxLevelCount; ++i) {
        const char* a = name;
        const char* b = kTxLevelNames[i];
        while (*a != '\0' && *a == *b) {
            ++a;
            ++b;
        }
        if (*a == '\0' && *b == '\0') {
            *out = i;
            return true;
        }
    }
    return false;
}

struct StateMessage {
    bool selected = false;  // this receiver's slot is the router's active slot
    KeyboardState keyboard;
    uint8_t buttons = 0;
    uint16_t consumer = 0;
    int16_t dx = 0;
    int16_t dy = 0;
    int8_t wheel = 0;
    int8_t pan = 0;
    uint32_t echo_epoch = 0;  // the receiver's epoch, as last authenticated by the router
    uint8_t slot = 0;         // 1-6: the receiver's current slot number (follows swaps); 0 unknown
    uint8_t color = 0xFF;     // router_core/slot_palette.hpp index; 0xFF unknown
    uint8_t tx_dbm = 0;       // transmit power the receiver should use; 0 keeps its own

    bool held() const { return !keyboard.empty() || buttons != 0 || consumer != 0; }
    bool has_motion() const { return dx != 0 || dy != 0 || wheel != 0 || pan != 0; }
};

struct StatusMessage {
    uint8_t leds = 0;            // host's lock LEDs (boot keyboard bits)
    bool usb_mounted = false;
    bool usb_suspended = false;
    bool remote_wakeup = false;  // host allows the receiver to wake it
    bool dozing = false;         // radio duty-cycled: frames land only in its wake windows
    uint16_t hold_releases = 0;  // times the receiver released held input on its own
    uint8_t fw_major = 0;
    uint8_t fw_minor = 0;
    uint32_t echo_epoch = 0;  // the router's epoch, as last authenticated by the receiver
    int8_t temp_c = kNoTemperature;  // chip temperature
    uint8_t tx_dbm = 0;              // transmit power in use
};

constexpr size_t kStateSize = 25;
constexpr size_t kStatusSize = 13;

bool message_type(const uint8_t* msg, size_t len, MessageType* out);
size_t encode_state(const StateMessage& state, uint8_t* out, size_t cap);
bool decode_state(const uint8_t* msg, size_t len, StateMessage* out);
size_t encode_unbind(uint8_t* out, size_t cap);
size_t encode_status(const StatusMessage& status, uint8_t* out, size_t cap);
bool decode_status(const uint8_t* msg, size_t len, StatusMessage* out);

// Accepts strictly increasing (epoch, counter). Duplicates (the radio
// retransmits when an ACK is lost) and replays are both rejected.
// Call would_accept() before decrypting and commit() only after the tag
// verified, so forged frames cannot move the window.
class ReplayGuard {
public:
    void reset(uint32_t min_epoch = 0) {
        epoch_ = min_epoch;
        counter_ = 0;
    }
    bool would_accept(uint32_t epoch, uint32_t counter) const {
        return epoch > epoch_ || (epoch == epoch_ && counter > counter_);
    }
    void commit(uint32_t epoch, uint32_t counter) {
        epoch_ = epoch;
        counter_ = counter;
    }
    uint32_t epoch() const { return epoch_; }

private:
    uint32_t epoch_ = 0;
    uint32_t counter_ = 0;
};

// ---- USB provisioning --------------------------------------------------------
//
// A receiver is bound by plugging it into the router's USB host port. Its mouse
// HID interface also carries a vendor collection with feature reports; the router reads
// the identity and writes the key over the cable, never over the air.

constexpr uint16_t kReceiverVid = 0x303A;  // Espressif
constexpr uint16_t kReceiverPid = 0x8352;  // project-local; change if it collides
constexpr uint8_t kConfigInterface = 1;
constexpr uint16_t kConfigUsagePage = 0xFF48;  // vendor-defined ("H")
constexpr uint8_t kIdentityReportId = 3;  // 1 and 2 are the mouse and consumer reports
constexpr uint8_t kBindReportId = 4;
constexpr uint8_t kUnbindReportId = 5;
constexpr size_t kIdentityReportSize = 24;  // without the report ID
constexpr size_t kBindReportSize = 36;
constexpr size_t kUnbindReportSize = 4;

struct Identity {
    uint8_t mac[6] = {};  // the receiver's ESP-NOW address
    uint8_t fw_major = 0;
    uint8_t fw_minor = 0;
    bool bound = false;
    uint8_t router_mac[6] = {};
    uint8_t slot = 0;  // 0-based
    uint8_t channel = 0;
};

struct BindRequest {
    uint8_t router_mac[6] = {};
    uint8_t channel = 1;
    uint8_t slot = 0;  // 0-based
    uint8_t key[kKeySize] = {};
    uint32_t router_epoch = 0;  // frames from older router epochs are rejected
};

size_t encode_identity(const Identity& identity, uint8_t* out, size_t cap);
bool decode_identity(const uint8_t* data, size_t len, Identity* out);
size_t encode_bind(const BindRequest& bind, uint8_t* out, size_t cap);
bool decode_bind(const uint8_t* data, size_t len, BindRequest* out);
size_t encode_unbind_request(uint8_t* out, size_t cap);
bool decode_unbind_request(const uint8_t* data, size_t len);

}  // namespace router::dongle
