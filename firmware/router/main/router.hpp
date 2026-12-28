#pragma once

#include <cstdint>

#include "esp_err.h"
#include "router_core/dongle_protocol.hpp"
#include "router_core/hid_types.hpp"

// The router task owns all runtime state. Every other context (NimBLE host
// task, USB host tasks, button timer, console reader) only posts messages here.
namespace router {

enum class BleEvent : uint8_t {
    kStackReady,
    kStackReset,
    kAdvertisingStopped,
    kConnected,
    kDisconnected,
    kEncryptionChanged,
    kPasskeyRequested,
    kPasskeyDisplayed,
    kNumericComparison,
    kPairingComplete,
    kBondStored,
    kBondDeleted,
    kBondRejected,
    kRepeatPairing,
    kSubscribe,
    kConnParamsUpdated,
    kLedOutput,
    kProtocolMode,
    kMtu,
};

struct BleEventData {
    BleEvent type = BleEvent::kStackReady;
    uint16_t conn_handle = 0;
    int32_t status = 0;       // NimBLE status or HCI reason
    int slot = -1;
    uint32_t value = 0;       // passkey, LED bits, MTU, attr handle, protocol mode
    bool flag_a = false;      // encrypted / notify / repeat-pairing allowed
    bool flag_b = false;      // authenticated
    bool flag_c = false;      // bonded
    uint8_t key_size = 0;
    uint16_t interval = 0;    // 1.25 ms units
    uint16_t latency = 0;
    uint16_t timeout = 0;     // 10 ms units
    uint8_t peer_type = 0;
    uint8_t peer[6] = {};
};

struct UsbAttachData {
    uint8_t source = 0;
    uint8_t device_address = 0;
    uint8_t interface = 0;
    uint16_t vid = 0;
    uint16_t pid = 0;
    bool keyboard = false;
    bool mouse = false;
    bool consumer = false;
    bool led_output = false;
    bool boot_protocol = false;
};

// ESP-NOW traffic, copied out of the Wi-Fi task.
struct RadioData {
    uint8_t mac[6] = {};
    int8_t rssi = 0;
    bool delivered = false;  // kRadioSent
    uint8_t length = 0;
    uint8_t frame[dongle::kMaxFrame] = {};
};

// A receiver plugged into the router's USB port (its provisioning interface).
struct ReceiverUsbData {
    uint8_t source = 0;
    bool identity_ok = false;
    dongle::Identity identity;
    bool bind_ok = false;  // kReceiverBindResult
    int slot = -1;
};

enum class ButtonGesture : uint8_t { kShort, kLongArmed, kLong };

enum class MsgType : uint8_t {
    kUsbInput,
    kUsbAttached,
    kUsbDetached,
    kUsbError,
    kBle,
    kButton,
    kCommand,
    kRadioRx,
    kRadioSent,
    kReceiverAttached,
    kReceiverBindResult,
};

struct RouterMsg {
    MsgType type = MsgType::kCommand;
    uint32_t t_us = 0;
    uint8_t source = 0;
    DecodedInput input;
    UsbAttachData usb;
    BleEventData ble;
    RadioData radio;
    ReceiverUsbData receiver;
    ButtonGesture button = ButtonGesture::kShort;
    char text[192] = {};
};

esp_err_t start();

// Thread-safe posting helpers. They never block; a full queue is counted.
void post(const RouterMsg& msg);
void post_ble(const BleEventData& event);
// Where a console command came from; its reply goes back the same way.
constexpr uint8_t kOriginUart = 0;
constexpr uint8_t kOriginBle = 1;
void post_command(const char* line, uint8_t origin = kOriginUart);
void post_button(ButtonGesture gesture);

}  // namespace router
