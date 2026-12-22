#pragma once

#include <cstdint>

#include "esp_err.h"
#include "router_core/report_scheduler.hpp"

// NimBLE peripheral exposing HID-over-GATT (HID, Battery and Device Information
// services). Owned by the router task: every function here is called from the
// router task only. Stack events are posted back with post_ble().
namespace router::ble {

esp_err_t init();

// Only valid while not advertising and not connected (the link controller
// guarantees this).
esp_err_t apply_identity(const uint8_t address[6], const char* name);

// pairing=true: general discoverable, pairable. pairing=false: connectable but
// not discoverable, so occupied slots never appear in "add device" lists.
esp_err_t start_advertising(bool pairing, bool fast);
void stop_advertising();
esp_err_t terminate(uint16_t conn_handle, uint8_t hci_reason);

// IO capability for the next pairing: KeyboardOnly + MITM when a keyboard can
// type the passkey, otherwise NoInputNoOutput (Just Works).
void configure_pairing(bool keyboard_io);

esp_err_t inject_passkey(uint16_t conn_handle, uint32_t passkey);
esp_err_t request_conn_params(uint16_t conn_handle, bool fallback);
void indicate_service_changed();

enum class SendResult : uint8_t { kSent, kNoBuffers, kNotSubscribed, kError };
SendResult send(uint16_t conn_handle, const OutgoingReport& report);
bool subscribed(ReportKind kind);
void clear_subscriptions();

// Serial channel (Nordic-UART-style GATT service) carrying the console line
// protocol for the management tool. Only bonded, encrypted hosts may write.
// serial_write_line is called from the router task only; whole lines are
// queued or dropped, never split.
void serial_write_line(const char* line);
bool serial_active();
uint32_t serial_drops();
// Updates the GAP device name in place (advertising data follows on the next start).
void set_device_name(const char* name);
bool boot_protocol();

}  // namespace router::ble
