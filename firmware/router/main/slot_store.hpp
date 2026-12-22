#pragma once

#include <array>
#include <cstdint>

#include "esp_err.h"
#include "router_core/hid_types.hpp"
#include "router_core/input_pipeline.hpp"

// Per-slot identity and bond storage.
//
// Each slot record holds the slot's static random address, the bond (our and
// the peer's security material) and the peer's CCCD subscriptions. The router
// installs this module as NimBLE's store backend: the stack only ever sees the
// active slot's record, so switching slots is just changing which record is
// active. Nothing is copied in or out of a global bond table.
//
// A slot holds at most one peer. Lookups therefore ignore the peer address
// (which may be an unresolved RPA); a peer without the LTK still cannot
// encrypt.
//
// Bond writes are accepted only while the pairing window is open for the
// active slot.
namespace router::slots {

constexpr size_t kLabelMax = 32;  // bytes of UTF-8, excluding the terminator

struct SlotInfo {
    bool paired = false;
    uint8_t address[6] = {};
    uint32_t generation = 0;  // bumps on every clear (address rotation)
    uint16_t gatt_version = 0;
    bool authenticated = false;
    bool secure_connections = false;
    uint8_t key_size = 0;
    uint8_t peer_type = 0;
    uint8_t peer[6] = {};
    uint8_t cccd_count = 0;
    bool receiver = false;  // served by a USB receiver over ESP-NOW instead of BLE
    uint8_t receiver_mac[6] = {};
    uint8_t receiver_tx_level = 1;
    char label[kLabelMax + 1] = {};  // the user's name for the slot; never advertised
};

// A slot's receiver: its ESP-NOW address and the link key it was given over USB.
struct ReceiverBinding {
    bool present = false;
    uint8_t mac[6] = {};
    uint8_t key[16] = {};
    uint8_t channel = 1;
    uint8_t tx_level = 1;  // router_core dongle::kTxLevelDbm index: low, default, high
};

struct Config {
    uint8_t extra_buttons = 0;  // 0 = consumer back/forward, 1 = mouse buttons 4/5
    uint16_t settle_ms = 500;
    uint16_t cooldown_ms = 250;
    HotkeyConfig hotkeys;
};

esp_err_t init();
// Points NimBLE's store callbacks at this module. Call before the host starts.
void install_ble_store();

// The advertised name: HIDRTR_<COLOUR>_<N>, from the slot's colour.
const char* name(int slot);
// The slot's colour (router_core/slot_palette.hpp). It belongs to the slot
// number: swap() leaves colours where they are.
const char* color(int slot);
uint8_t color_index(int slot);
// ESP_ERR_INVALID_STATE when another slot already has that colour.
esp_err_t set_color(int slot, uint8_t color);
SlotInfo info(int slot);
std::array<bool, kSlotCount> paired_flags();

void set_active(int slot);
int active();
void set_pairing_window(int slot);  // -1 closes it
int pairing_window();

esp_err_t clear(int slot);  // erase bond, subscriptions and receiver; rotate the address (label kept)
esp_err_t set_gatt_version(int slot, uint16_t version);
esp_err_t set_label(int slot, const char* label);  // truncated to kLabelMax bytes
// Exchanges two slot records (identity, bond, receiver, label). The active and
// pairing-window indices follow the records.
esp_err_t swap(int a, int b);

std::array<bool, kSlotCount> receiver_flags();
ReceiverBinding receiver(int slot);
// Only for a slot with neither a bond nor a receiver (the router checks).
esp_err_t set_receiver(int slot, const ReceiverBinding& binding);
esp_err_t set_receiver_tx_level(int slot, uint8_t level);  // the receiver's power moves with it on swap

int load_active_slot();
esp_err_t save_active_slot(int slot);

Config load_config();
esp_err_t save_config(const Config& config);

esp_err_t factory_reset();

}  // namespace router::slots
