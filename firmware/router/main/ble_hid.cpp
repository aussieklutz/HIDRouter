#include "ble_hid.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "router.hpp"
#include "router_core/ble_report_map.hpp"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "slot_store.hpp"

namespace router::ble {

namespace {

constexpr const char* kTag = "ble";
constexpr uint16_t kAppearanceKeyboard = 0x03C1;
constexpr uint16_t kVendorId = 0x303A;
constexpr uint16_t kProductId = 0x4002;
constexpr uint16_t kProductVersion = 0x0300;

// Attribute identifiers passed as the access-callback argument.
enum Attr : uintptr_t {
    kHidInfo,
    kReportMapAttr,
    kControlPoint,
    kProtocolMode,
    kKeyboardIn,
    kKeyboardOut,
    kMouseIn,
    kConsumerIn,
    kBootKeyboardIn,
    kBootKeyboardOut,
    kBootMouseIn,
    kRefKeyboardIn,
    kRefKeyboardOut,
    kRefMouseIn,
    kRefConsumerIn,
    kBatteryLevel,
    kManufacturer,
    kModel,
    kPnpId,
    kSerialRx,
    kSerialTx,
};

const ble_uuid16_t kUuidHidService = BLE_UUID16_INIT(0x1812);
const ble_uuid16_t kUuidHidInfo = BLE_UUID16_INIT(0x2A4A);
const ble_uuid16_t kUuidReportMap = BLE_UUID16_INIT(0x2A4B);
const ble_uuid16_t kUuidControlPoint = BLE_UUID16_INIT(0x2A4C);
const ble_uuid16_t kUuidReport = BLE_UUID16_INIT(0x2A4D);
const ble_uuid16_t kUuidProtocolMode = BLE_UUID16_INIT(0x2A4E);
const ble_uuid16_t kUuidBootKeyboardIn = BLE_UUID16_INIT(0x2A22);
const ble_uuid16_t kUuidBootKeyboardOut = BLE_UUID16_INIT(0x2A32);
const ble_uuid16_t kUuidBootMouseIn = BLE_UUID16_INIT(0x2A33);
const ble_uuid16_t kUuidReportReference = BLE_UUID16_INIT(0x2908);
const ble_uuid16_t kUuidBatteryService = BLE_UUID16_INIT(0x180F);
const ble_uuid16_t kUuidBatteryLevel = BLE_UUID16_INIT(0x2A19);
const ble_uuid16_t kUuidDeviceInfo = BLE_UUID16_INIT(0x180A);
const ble_uuid16_t kUuidManufacturer = BLE_UUID16_INIT(0x2A29);
const ble_uuid16_t kUuidModel = BLE_UUID16_INIT(0x2A24);
const ble_uuid16_t kUuidPnpId = BLE_UUID16_INIT(0x2A50);
// Serial channel for the management tool, laid out like the Nordic UART Service
// (6E40000x-B5A3-F393-E0A9-E50E24DCCA9E) so generic tools can talk to it too.
const ble_uuid128_t kUuidSerialService = BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3,
                                                          0xA3, 0xB5, 0x01, 0x00, 0x40, 0x6E);
const ble_uuid128_t kUuidSerialRx = BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3,
                                                     0xB5, 0x02, 0x00, 0x40, 0x6E);
const ble_uuid128_t kUuidSerialTx = BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3,
                                                     0xB5, 0x03, 0x00, 0x40, 0x6E);
constexpr size_t kSerialLineMax = 190;  // matches the UART console
constexpr size_t kSerialTxBuffer = 8192;

uint16_t h_keyboard_in = 0;
uint16_t h_keyboard_out = 0;
uint16_t h_mouse_in = 0;
uint16_t h_consumer_in = 0;
uint16_t h_boot_keyboard_in = 0;
uint16_t h_boot_keyboard_out = 0;
uint16_t h_boot_mouse_in = 0;
uint16_t h_battery = 0;
uint16_t h_protocol_mode = 0;
uint16_t h_serial_tx = 0;

std::atomic<bool> g_sub_keyboard{false};
std::atomic<bool> g_sub_mouse{false};
std::atomic<bool> g_sub_consumer{false};
std::atomic<bool> g_sub_boot_keyboard{false};
std::atomic<bool> g_sub_boot_mouse{false};
std::atomic<bool> g_sub_serial{false};
std::atomic<uint16_t> g_conn_handle{BLE_HS_CONN_HANDLE_NONE};
StreamBufferHandle_t g_serial_tx = nullptr;
std::atomic<uint32_t> g_serial_drops{0};
// Assembled on the NimBLE host task only (GATT writes).
char g_serial_line[kSerialLineMax + 1];
size_t g_serial_length = 0;
bool g_serial_overflow = false;
std::atomic<uint8_t> g_protocol_mode{1};  // 1 = report, 0 = boot

// Last values, served on reads.
uint8_t g_keyboard_value[ble_hid::kKeyboardInputSize] = {};
uint8_t g_mouse_value[ble_hid::kMouseInputSize] = {};
uint8_t g_consumer_value[ble_hid::kConsumerInputSize] = {};
uint8_t g_boot_mouse_value[ble_hid::kBootMouseInputSize] = {};
std::atomic<uint8_t> g_leds{0};

char g_name[16] = "HIDRTR";

const uint8_t kHidInformation[4] = {0x11, 0x01, 0x00, 0x02};  // HID 1.11, country 0, normally connectable
const uint8_t kRefKeyboardInValue[2] = {ble_hid::kKeyboardReportId, 0x01};
const uint8_t kRefKeyboardOutValue[2] = {ble_hid::kKeyboardReportId, 0x02};
const uint8_t kRefMouseInValue[2] = {ble_hid::kMouseReportId, 0x01};
const uint8_t kRefConsumerInValue[2] = {ble_hid::kConsumerReportId, 0x01};
const char kManufacturerName[] = "HID Router";
const char kModelName[] = "HIDRTR-3";
const uint8_t kPnp[7] = {
    0x02,  // vendor ID source: USB-IF
    kVendorId & 0xFF, kVendorId >> 8, kProductId & 0xFF, kProductId >> 8, kProductVersion & 0xFF, kProductVersion >> 8,
};
const uint8_t kBatteryValue = 100;

int append(ble_gatt_access_ctxt* ctxt, const void* data, size_t length) {
    return os_mbuf_append(ctxt->om, data, length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

int read_one_byte(ble_gatt_access_ctxt* ctxt, uint8_t* out) {
    if (OS_MBUF_PKTLEN(ctxt->om) != 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return ble_hs_mbuf_to_flat(ctxt->om, out, 1, nullptr) == 0 ? 0 : BLE_ATT_ERR_UNLIKELY;
}

void post_simple(BleEvent type, uint16_t conn_handle, int32_t status = 0, uint32_t value = 0) {
    BleEventData event;
    event.type = type;
    event.conn_handle = conn_handle;
    event.status = status;
    event.value = value;
    post_ble(event);
}

int access(uint16_t conn_handle, uint16_t attr_handle, ble_gatt_access_ctxt* ctxt, void* arg) {
    (void)attr_handle;
    const auto attr = static_cast<Attr>(reinterpret_cast<uintptr_t>(arg));
    const bool is_read = ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR || ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC;

    if (is_read) {
        switch (attr) {
            case kHidInfo:
                return append(ctxt, kHidInformation, sizeof(kHidInformation));
            case kReportMapAttr:
                return append(ctxt, ble_hid::kReportMap, ble_hid::kReportMapSize);
            case kProtocolMode: {
                const uint8_t mode = g_protocol_mode.load();
                return append(ctxt, &mode, 1);
            }
            case kKeyboardIn:
            case kBootKeyboardIn:
                return append(ctxt, g_keyboard_value, sizeof(g_keyboard_value));
            case kKeyboardOut:
            case kBootKeyboardOut: {
                const uint8_t leds = g_leds.load();
                return append(ctxt, &leds, 1);
            }
            case kMouseIn:
                return append(ctxt, g_mouse_value, sizeof(g_mouse_value));
            case kBootMouseIn:
                return append(ctxt, g_boot_mouse_value, sizeof(g_boot_mouse_value));
            case kConsumerIn:
                return append(ctxt, g_consumer_value, sizeof(g_consumer_value));
            case kRefKeyboardIn:
                return append(ctxt, kRefKeyboardInValue, 2);
            case kRefKeyboardOut:
                return append(ctxt, kRefKeyboardOutValue, 2);
            case kRefMouseIn:
                return append(ctxt, kRefMouseInValue, 2);
            case kRefConsumerIn:
                return append(ctxt, kRefConsumerInValue, 2);
            case kBatteryLevel:
                return append(ctxt, &kBatteryValue, 1);
            case kManufacturer:
                return append(ctxt, kManufacturerName, sizeof(kManufacturerName) - 1);
            case kModel:
                return append(ctxt, kModelName, sizeof(kModelName) - 1);
            case kPnpId:
                return append(ctxt, kPnp, sizeof(kPnp));
            default:
                return BLE_ATT_ERR_READ_NOT_PERMITTED;
        }
    }

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
    switch (attr) {
        case kKeyboardOut:
        case kBootKeyboardOut: {
            uint8_t leds = 0;
            const int rc = read_one_byte(ctxt, &leds);
            if (rc == 0) {
                g_leds.store(leds);
                post_simple(BleEvent::kLedOutput, conn_handle, 0, leds);
            }
            return rc;
        }
        case kProtocolMode: {
            uint8_t mode = 0;
            const int rc = read_one_byte(ctxt, &mode);
            if (rc == 0 && mode <= 1) {
                g_protocol_mode.store(mode);
                post_simple(BleEvent::kProtocolMode, conn_handle, 0, mode);
            }
            return rc;
        }
        case kControlPoint:
            return 0;  // suspend / exit suspend: nothing to do on a USB-powered router
        case kSerialRx: {
            // The console can clear bonds and select slots: only a bonded,
            // encrypted host (one that already types into this router) may use it.
            ble_gap_conn_desc desc = {};
            if (ble_gap_conn_find(conn_handle, &desc) != 0 || !desc.sec_state.encrypted || !desc.sec_state.bonded) {
                return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
            }
            uint8_t data[256];
            uint16_t length = 0;
            if (ble_hs_mbuf_to_flat(ctxt->om, data, sizeof(data), &length) != 0) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            for (uint16_t i = 0; i < length; ++i) {
                const char c = static_cast<char>(data[i]);
                if (c == '\r' || c == '\n') {
                    if (!g_serial_overflow && g_serial_length > 0) {
                        g_serial_line[g_serial_length] = '\0';
                        post_command(g_serial_line, kOriginBle);
                    }
                    g_serial_length = 0;
                    g_serial_overflow = false;
                } else if (g_serial_length < kSerialLineMax) {
                    g_serial_line[g_serial_length++] = c;
                } else {
                    g_serial_overflow = true;
                }
            }
            return 0;
        }
        default:
            return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
}

void* arg(Attr attr) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(attr));
}

constexpr ble_gatt_chr_flags kReadEnc = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC;
constexpr ble_gatt_chr_flags kInputFlags = kReadEnc | BLE_GATT_CHR_F_NOTIFY;
constexpr ble_gatt_chr_flags kOutputFlags =
    kReadEnc | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC;

ble_gatt_dsc_def g_ref_keyboard_in[] = {
    {.uuid = &kUuidReportReference.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = access, .arg = arg(kRefKeyboardIn)},
    {},
};
ble_gatt_dsc_def g_ref_keyboard_out[] = {
    {.uuid = &kUuidReportReference.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = access, .arg = arg(kRefKeyboardOut)},
    {},
};
ble_gatt_dsc_def g_ref_mouse_in[] = {
    {.uuid = &kUuidReportReference.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = access, .arg = arg(kRefMouseIn)},
    {},
};
ble_gatt_dsc_def g_ref_consumer_in[] = {
    {.uuid = &kUuidReportReference.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = access, .arg = arg(kRefConsumerIn)},
    {},
};

// Attribute order is part of the GATT layout contract: bump
// ble_hid::kGattLayoutVersion whenever anything below changes.
ble_gatt_chr_def g_hid_chrs[] = {
    {.uuid = &kUuidHidInfo.u, .access_cb = access, .arg = arg(kHidInfo), .flags = kReadEnc},
    {.uuid = &kUuidReportMap.u, .access_cb = access, .arg = arg(kReportMapAttr), .flags = kReadEnc},
    {.uuid = &kUuidControlPoint.u, .access_cb = access, .arg = arg(kControlPoint),
     .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC},
    {.uuid = &kUuidProtocolMode.u, .access_cb = access, .arg = arg(kProtocolMode),
     .flags = kReadEnc | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC, .val_handle = &h_protocol_mode},
    {.uuid = &kUuidReport.u, .access_cb = access, .arg = arg(kKeyboardIn), .descriptors = g_ref_keyboard_in,
     .flags = kInputFlags, .val_handle = &h_keyboard_in},
    {.uuid = &kUuidReport.u, .access_cb = access, .arg = arg(kKeyboardOut), .descriptors = g_ref_keyboard_out,
     .flags = kOutputFlags, .val_handle = &h_keyboard_out},
    {.uuid = &kUuidReport.u, .access_cb = access, .arg = arg(kMouseIn), .descriptors = g_ref_mouse_in,
     .flags = kInputFlags, .val_handle = &h_mouse_in},
    {.uuid = &kUuidReport.u, .access_cb = access, .arg = arg(kConsumerIn), .descriptors = g_ref_consumer_in,
     .flags = kInputFlags, .val_handle = &h_consumer_in},
    {.uuid = &kUuidBootKeyboardIn.u, .access_cb = access, .arg = arg(kBootKeyboardIn), .flags = kInputFlags,
     .val_handle = &h_boot_keyboard_in},
    {.uuid = &kUuidBootKeyboardOut.u, .access_cb = access, .arg = arg(kBootKeyboardOut), .flags = kOutputFlags,
     .val_handle = &h_boot_keyboard_out},
    {.uuid = &kUuidBootMouseIn.u, .access_cb = access, .arg = arg(kBootMouseIn), .flags = kInputFlags,
     .val_handle = &h_boot_mouse_in},
    {},
};

ble_gatt_chr_def g_battery_chrs[] = {
    {.uuid = &kUuidBatteryLevel.u, .access_cb = access, .arg = arg(kBatteryLevel),
     .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY, .val_handle = &h_battery},
    {},
};

ble_gatt_chr_def g_device_info_chrs[] = {
    {.uuid = &kUuidManufacturer.u, .access_cb = access, .arg = arg(kManufacturer), .flags = BLE_GATT_CHR_F_READ},
    {.uuid = &kUuidModel.u, .access_cb = access, .arg = arg(kModel), .flags = BLE_GATT_CHR_F_READ},
    {.uuid = &kUuidPnpId.u, .access_cb = access, .arg = arg(kPnpId), .flags = BLE_GATT_CHR_F_READ},
    {},
};

ble_gatt_chr_def g_serial_chrs[] = {
    {.uuid = &kUuidSerialRx.u, .access_cb = access, .arg = arg(kSerialRx),
     .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC},
    {.uuid = &kUuidSerialTx.u, .access_cb = access, .arg = arg(kSerialTx), .flags = BLE_GATT_CHR_F_NOTIFY,
     .val_handle = &h_serial_tx},
    {},
};

const ble_gatt_svc_def g_services[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kUuidDeviceInfo.u, .characteristics = g_device_info_chrs},
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kUuidBatteryService.u, .characteristics = g_battery_chrs},
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kUuidHidService.u, .characteristics = g_hid_chrs},
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kUuidSerialService.u, .characteristics = g_serial_chrs},
    {},
};

size_t serial_chunk_capacity() {
    const uint16_t conn = g_conn_handle.load();
    const uint16_t mtu = conn == BLE_HS_CONN_HANDLE_NONE ? 23 : ble_att_mtu(conn);
    const size_t payload = mtu > 3 ? mtu - 3u : 20u;
    return payload < 244 ? payload : 244;
}

// Drains the serial TX buffer as notifications. HID reports share the stack's
// buffers; on ENOMEM this backs off instead of starving them.
void serial_task(void*) {
    uint8_t chunk[244];
    size_t have = 0;
    for (;;) {
        if (have == 0) {
            have = xStreamBufferReceive(g_serial_tx, chunk, serial_chunk_capacity(), portMAX_DELAY);
            continue;
        }
        const uint16_t conn = g_conn_handle.load();
        if (conn == BLE_HS_CONN_HANDLE_NONE || !g_sub_serial.load()) {
            have = 0;
            continue;
        }
        os_mbuf* om = ble_hs_mbuf_from_flat(chunk, have);
        if (om == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        const int rc = ble_gatts_notify_custom(conn, h_serial_tx, om);  // consumes om
        if (rc == BLE_HS_ENOMEM) {
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            have = 0;
        }
    }
}

void copy_peer(const ble_addr_t& addr, BleEventData* event) {
    event->peer_type = addr.type;
    std::memcpy(event->peer, addr.val, 6);
}

void update_subscription(uint16_t attr_handle, bool notify) {
    if (attr_handle == h_keyboard_in) {
        g_sub_keyboard.store(notify);
    } else if (attr_handle == h_mouse_in) {
        g_sub_mouse.store(notify);
    } else if (attr_handle == h_consumer_in) {
        g_sub_consumer.store(notify);
    } else if (attr_handle == h_boot_keyboard_in) {
        g_sub_boot_keyboard.store(notify);
    } else if (attr_handle == h_boot_mouse_in) {
        g_sub_boot_mouse.store(notify);
    } else if (attr_handle == h_serial_tx) {
        g_sub_serial.store(notify);
    }
}

int gap_event(ble_gap_event* event, void* arg) {
    (void)arg;
    ble_gap_conn_desc desc = {};
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT: {
            if (event->connect.status != 0) {
                post_simple(BleEvent::kAdvertisingStopped, 0, event->connect.status);
                return 0;
            }
            BleEventData data;
            data.type = BleEvent::kConnected;
            data.conn_handle = event->connect.conn_handle;
            if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
                copy_peer(desc.peer_ota_addr, &data);
                data.interval = desc.conn_itvl;
                data.latency = desc.conn_latency;
                data.timeout = desc.supervision_timeout;
            }
            g_protocol_mode.store(1);  // every connection starts in report protocol
            g_conn_handle.store(event->connect.conn_handle);
            g_serial_length = 0;
            g_serial_overflow = false;
            post_ble(data);
            // Ask the host to encrypt now: bonded hosts restore the link (and
            // their subscriptions) immediately; in pairing mode this prompts
            // the host to pair.
            ble_gap_security_initiate(event->connect.conn_handle);
            return 0;
        }
        case BLE_GAP_EVENT_DISCONNECT: {
            BleEventData data;
            data.type = BleEvent::kDisconnected;
            data.conn_handle = event->disconnect.conn.conn_handle;
            data.status = event->disconnect.reason;
            copy_peer(event->disconnect.conn.peer_ota_addr, &data);
            g_conn_handle.store(BLE_HS_CONN_HANDLE_NONE);
            g_sub_serial.store(false);
            post_ble(data);
            return 0;
        }
        case BLE_GAP_EVENT_ADV_COMPLETE:
            post_simple(BleEvent::kAdvertisingStopped, 0, event->adv_complete.reason);
            return 0;
        case BLE_GAP_EVENT_ENC_CHANGE: {
            BleEventData data;
            data.type = BleEvent::kEncryptionChanged;
            data.conn_handle = event->enc_change.conn_handle;
            data.status = event->enc_change.status;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
                data.flag_a = desc.sec_state.encrypted;
                data.flag_b = desc.sec_state.authenticated;
                data.flag_c = desc.sec_state.bonded;
                data.key_size = desc.sec_state.key_size;
                copy_peer(desc.peer_id_addr, &data);
            }
            post_ble(data);
            return 0;
        }
        case BLE_GAP_EVENT_PASSKEY_ACTION: {
            ble_sm_io io = {};
            switch (event->passkey.params.action) {
                case BLE_SM_IOACT_INPUT:
                    post_simple(BleEvent::kPasskeyRequested, event->passkey.conn_handle);
                    return 0;
                case BLE_SM_IOACT_DISP:
                    // Only reachable when the host is also keyboard-only. The
                    // tools can show this number; there is no display.
                    io.action = BLE_SM_IOACT_DISP;
                    io.passkey = esp_random() % 1000000;
                    post_simple(BleEvent::kPasskeyDisplayed, event->passkey.conn_handle, 0, io.passkey);
                    return ble_sm_inject_io(event->passkey.conn_handle, &io);
                case BLE_SM_IOACT_NUMCMP:
                    // Not reachable with KeyboardOnly/NoIO capabilities; never
                    // auto-confirm a comparison nobody can see.
                    io.action = BLE_SM_IOACT_NUMCMP;
                    io.numcmp_accept = 0;
                    post_simple(BleEvent::kNumericComparison, event->passkey.conn_handle, 0,
                                event->passkey.params.numcmp);
                    return ble_sm_inject_io(event->passkey.conn_handle, &io);
                default:
                    return 0;
            }
        }
        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            const bool allowed = slots::pairing_window() >= 0 && slots::pairing_window() == slots::active();
            BleEventData data;
            data.type = BleEvent::kRepeatPairing;
            data.conn_handle = event->repeat_pairing.conn_handle;
            data.flag_a = allowed;
            post_ble(data);
            if (!allowed || ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) != 0) {
                return BLE_GAP_REPEAT_PAIRING_IGNORE;
            }
            ble_store_util_delete_peer(&desc.peer_id_addr);
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }
        case BLE_GAP_EVENT_PARING_COMPLETE:
            post_simple(BleEvent::kPairingComplete, event->pairing_complete.conn_handle,
                        event->pairing_complete.status);
            return 0;
        case BLE_GAP_EVENT_SUBSCRIBE: {
            update_subscription(event->subscribe.attr_handle, event->subscribe.cur_notify != 0);
            BleEventData data;
            data.type = BleEvent::kSubscribe;
            data.conn_handle = event->subscribe.conn_handle;
            data.value = event->subscribe.attr_handle;
            data.flag_a = event->subscribe.cur_notify != 0;
            data.status = event->subscribe.reason;
            post_ble(data);
            return 0;
        }
        case BLE_GAP_EVENT_CONN_UPDATE: {
            BleEventData data;
            data.type = BleEvent::kConnParamsUpdated;
            data.conn_handle = event->conn_update.conn_handle;
            data.status = event->conn_update.status;
            if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
                data.interval = desc.conn_itvl;
                data.latency = desc.conn_latency;
                data.timeout = desc.supervision_timeout;
            }
            post_ble(data);
            return 0;
        }
        case BLE_GAP_EVENT_MTU:
            post_simple(BleEvent::kMtu, event->mtu.conn_handle, 0, event->mtu.value);
            return 0;
        default:
            return 0;
    }
}

void on_sync() {
    // With CONFIG_BT_NIMBLE_STATIC_TO_DYNAMIC, host start-up (privacy IRK setup)
    // calls ble_store_config_init(), which replaces the store callbacks with
    // NimBLE's own RAM store: bonds then bypass the per-slot store entirely.
    // Every sync follows that, so the slot store goes back in here.
    slots::install_ble_store();
    post_simple(BleEvent::kStackReady, 0);
}

void on_reset(int reason) {
    clear_subscriptions();
    post_simple(BleEvent::kStackReset, 0, reason);
}

void host_task(void*) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

}  // namespace

esp_err_t init() {
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb = &on_sync;
    ble_hs_cfg.reset_cb = &on_reset;
    slots::install_ble_store();

    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_KEYBOARD_ONLY;
    // Do not distribute our IRK: six identities sharing one IRK could be
    // linked (or deduplicated) by a host.
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_appearance_set(kAppearanceKeyboard);

    int rc = ble_gatts_count_cfg(g_services);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(g_services);
    }
    if (rc != 0) {
        ESP_LOGE(kTag, "GATT registration failed: rc=%d", rc);
        return ESP_FAIL;
    }

    g_serial_tx = xStreamBufferCreate(kSerialTxBuffer, 1);
    if (g_serial_tx == nullptr ||
        xTaskCreatePinnedToCore(&serial_task, "ble_serial", 3072, nullptr, 3, nullptr, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    nimble_port_freertos_init(&host_task);
    return ESP_OK;
}

esp_err_t apply_identity(const uint8_t address[6], const char* name) {
    int rc = ble_hs_id_set_rnd(address);
    if (rc != 0) {
        ESP_LOGE(kTag, "ble_hs_id_set_rnd failed: rc=%d", rc);
        return ESP_FAIL;
    }
    std::snprintf(g_name, sizeof(g_name), "%s", name);
    rc = ble_svc_gap_device_name_set(g_name);
    if (rc != 0) {
        ESP_LOGW(kTag, "device name set failed: rc=%d", rc);
    }
    return ESP_OK;
}

esp_err_t start_advertising(bool pairing, bool fast) {
    if (ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }

    ble_hs_adv_fields fields = {};
    // Reconnect mode is connectable but not discoverable.
    fields.flags = BLE_HS_ADV_F_BREDR_UNSUP | (pairing ? BLE_HS_ADV_F_DISC_GEN : 0);
    fields.name = reinterpret_cast<const uint8_t*>(g_name);
    fields.name_len = static_cast<uint8_t>(std::strlen(g_name));
    fields.name_is_complete = 1;
    fields.appearance = kAppearanceKeyboard;
    fields.appearance_is_present = 1;
    static const ble_uuid16_t kAdvUuids[] = {BLE_UUID16_INIT(0x1812)};
    fields.uuids16 = kAdvUuids;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(kTag, "adv fields rejected: rc=%d", rc);
        return ESP_FAIL;
    }

    ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = pairing ? BLE_GAP_DISC_MODE_GEN : BLE_GAP_DISC_MODE_NON;
    if (fast || pairing) {
        params.itvl_min = BLE_GAP_ADV_ITVL_MS(20);
        params.itvl_max = BLE_GAP_ADV_ITVL_MS(30);
    } else {
        params.itvl_min = BLE_GAP_ADV_ITVL_MS(150);
        params.itvl_max = BLE_GAP_ADV_ITVL_MS(200);
    }
    rc = ble_gap_adv_start(BLE_OWN_ADDR_RANDOM, nullptr, BLE_HS_FOREVER, &params, &gap_event, nullptr);
    if (rc != 0) {
        ESP_LOGE(kTag, "adv start failed: rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void stop_advertising() {
    if (ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }
}

esp_err_t terminate(uint16_t conn_handle, uint8_t hci_reason) {
    const int rc = ble_gap_terminate(conn_handle, hci_reason);
    if (rc == BLE_HS_ENOTCONN) {
        // Already gone: report it so the link controller does not wait for the watchdog.
        BleEventData data;
        data.type = BleEvent::kDisconnected;
        data.conn_handle = conn_handle;
        data.status = BLE_HS_ENOTCONN;
        post_ble(data);
        return ESP_OK;
    }
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(kTag, "terminate failed: rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void configure_pairing(bool keyboard_io) {
    ble_hs_cfg.sm_io_cap = keyboard_io ? BLE_HS_IO_KEYBOARD_ONLY : BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_mitm = keyboard_io ? 1 : 0;
}

esp_err_t inject_passkey(uint16_t conn_handle, uint32_t passkey) {
    ble_sm_io io = {};
    io.action = BLE_SM_IOACT_INPUT;
    io.passkey = passkey;
    const int rc = ble_sm_inject_io(conn_handle, &io);
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t request_conn_params(uint16_t conn_handle, bool fallback) {
    // 15 ms is accepted by Apple hosts (multiple of 15 ms, timeout 2-6 s) and
    // by Windows/Android. Fallback widens the maximum to 30 ms.
    ble_gap_upd_params params = {};
    params.itvl_min = 12;
    params.itvl_max = fallback ? 24 : 12;
    params.latency = 0;
    params.supervision_timeout = 400;  // 4 s
    const int rc = ble_gap_update_params(conn_handle, &params);
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

void indicate_service_changed() {
    ble_svc_gatt_changed(0x0001, 0xFFFF);
}

SendResult send(uint16_t conn_handle, const OutgoingReport& report) {
    uint8_t buffer[ble_hid::kMouseInputSize] = {};
    size_t length = 0;
    uint16_t handle = 0;
    bool subscribed_flag = false;
    const bool boot = g_protocol_mode.load() == 0;

    switch (report.kind) {
        case ReportKind::kKeyboard:
            ble_hid::encode_keyboard(report.keyboard, buffer);
            length = ble_hid::kKeyboardInputSize;
            std::memcpy(g_keyboard_value, buffer, length);
            handle = boot ? h_boot_keyboard_in : h_keyboard_in;
            subscribed_flag = boot ? g_sub_boot_keyboard.load() : g_sub_keyboard.load();
            break;
        case ReportKind::kMouse:
            if (boot) {
                ble_hid::encode_boot_mouse(report.mouse, buffer);
                length = ble_hid::kBootMouseInputSize;
                std::memcpy(g_boot_mouse_value, buffer, length);
                handle = h_boot_mouse_in;
                subscribed_flag = g_sub_boot_mouse.load();
            } else {
                ble_hid::encode_mouse(report.mouse, buffer);
                length = ble_hid::kMouseInputSize;
                std::memcpy(g_mouse_value, buffer, length);
                handle = h_mouse_in;
                subscribed_flag = g_sub_mouse.load();
            }
            break;
        case ReportKind::kConsumer:
            if (boot) {
                return SendResult::kNotSubscribed;  // no consumer report in boot protocol
            }
            ble_hid::encode_consumer(report.consumer, buffer);
            length = ble_hid::kConsumerInputSize;
            std::memcpy(g_consumer_value, buffer, length);
            handle = h_consumer_in;
            subscribed_flag = g_sub_consumer.load();
            break;
    }
    if (!subscribed_flag) {
        return SendResult::kNotSubscribed;
    }
    os_mbuf* om = ble_hs_mbuf_from_flat(buffer, length);
    if (om == nullptr) {
        return SendResult::kNoBuffers;
    }
    const int rc = ble_gatts_notify_custom(conn_handle, handle, om);  // consumes om
    if (rc == 0) {
        return SendResult::kSent;
    }
    return rc == BLE_HS_ENOMEM ? SendResult::kNoBuffers : SendResult::kError;
}

bool subscribed(ReportKind kind) {
    const bool boot = g_protocol_mode.load() == 0;
    switch (kind) {
        case ReportKind::kKeyboard:
            return boot ? g_sub_boot_keyboard.load() : g_sub_keyboard.load();
        case ReportKind::kMouse:
            return boot ? g_sub_boot_mouse.load() : g_sub_mouse.load();
        case ReportKind::kConsumer:
            return !boot && g_sub_consumer.load();
    }
    return false;
}

void serial_write_line(const char* line) {
    if (g_serial_tx == nullptr || !g_sub_serial.load() || g_conn_handle.load() == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    const size_t length = std::strlen(line);
    // Whole lines or nothing: a client must never see half a JSON object.
    if (xStreamBufferSpacesAvailable(g_serial_tx) < length + 1) {
        g_serial_drops.fetch_add(1);
        return;
    }
    xStreamBufferSend(g_serial_tx, line, length, 0);
    xStreamBufferSend(g_serial_tx, "\n", 1, 0);
}

bool serial_active() {
    return g_sub_serial.load() && g_conn_handle.load() != BLE_HS_CONN_HANDLE_NONE;
}

uint32_t serial_drops() {
    return g_serial_drops.load();
}

void set_device_name(const char* name) {
    std::snprintf(g_name, sizeof(g_name), "%s", name);
    ble_svc_gap_device_name_set(g_name);
}

void clear_subscriptions() {
    g_sub_keyboard.store(false);
    g_sub_mouse.store(false);
    g_sub_consumer.store(false);
    g_sub_boot_keyboard.store(false);
    g_sub_boot_mouse.store(false);
}

bool boot_protocol() {
    return g_protocol_mode.load() == 0;
}

}  // namespace router::ble
