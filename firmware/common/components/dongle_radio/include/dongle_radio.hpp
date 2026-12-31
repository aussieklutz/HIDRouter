#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "psa/crypto.h"
#include "router_core/dongle_protocol.hpp"

// ESP-NOW transport for the router <-> receiver link, shared by both firmwares.
//
// Wi-Fi runs in station mode on a fixed channel and never associates; ESP-NOW
// frames are sent unencrypted at the ESP-NOW level and sealed here with
// AES-128-CCM instead, so authentication and replay protection do not depend
// on ESP-NOW's peer-encryption limits or semantics.
namespace dongle_radio {

using ReceiveFn = void (*)(const uint8_t mac[6], int rssi, const uint8_t* data, size_t len);
using SentFn = void (*)(const uint8_t mac[6], bool delivered);

// Callbacks run in the Wi-Fi task: copy the data and hand it to your own task.
esp_err_t start(uint8_t channel, ReceiveFn on_receive, SentFn on_sent);
bool started();
uint8_t channel();
esp_err_t set_channel(uint8_t channel);

esp_err_t add_peer(const uint8_t mac[6]);
esp_err_t remove_peer(const uint8_t mac[6]);
// Rate of frames to a peer: 1 (the default), 6, 12 or 24 Mbit/s.
esp_err_t set_peer_rate(const uint8_t mac[6], uint8_t mbps);
// Connectionless modem sleep: the radio sleeps and wakes every interval_ms
// for window_ms (plus after each transmit). Off: listening all the time.
esp_err_t set_power_save(bool on, uint16_t interval_ms, uint16_t window_ms);
// Maximum transmit power, 2-20 dBm. Valid once started.
esp_err_t set_tx_power(int dbm);

// Non-blocking. ESP_ERR_ESPNOW_NO_MEM means the driver queue is full: retry later.
esp_err_t send(const uint8_t mac[6], const uint8_t* frame, size_t len);

// The ESP-NOW source address. Valid before start().
void station_mac(uint8_t out[6]);

// Frame numbering: (epoch, counter) never repeats for a key. The epoch is a
// boot counter persisted in NVS before it is used; the counter restarts at 1.
class FrameCounter {
public:
    // Reads, increments and persists the epoch. Call once per boot.
    esp_err_t begin(const char* nvs_namespace);
    router::dongle::Header next(router::dongle::Direction direction);
    uint32_t epoch() const { return epoch_; }

private:
    const char* namespace_ = nullptr;
    uint32_t epoch_ = 0;
    uint32_t counter_ = 0;
};

class Cipher {
public:
    Cipher() = default;
    Cipher(const Cipher&) = delete;
    Cipher& operator=(const Cipher&) = delete;
    ~Cipher() { clear(); }

    bool set_key(const uint8_t key[router::dongle::kKeySize]);
    void clear();
    bool ready() const { return key_ != 0; }

    // header + ciphertext + tag. Returns the frame length, or 0.
    size_t seal(const router::dongle::Header& header, const uint8_t* msg, size_t len, uint8_t* frame,
                size_t cap) const;
    // Verifies and decrypts; header fields are only trustworthy when this returns true.
    bool open(const uint8_t* frame, size_t len, router::dongle::Header* header, uint8_t* msg, size_t cap,
              size_t* msg_len) const;

private:
    psa_key_id_t key_ = 0;
};

}  // namespace dongle_radio
