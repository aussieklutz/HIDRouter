#pragma once

// C surface of the router hardware/app drivers. The router orchestrator lives
// in Rust; this component compiles the proven C/C++ drivers (USB host HID,
// NimBLE HID, slot store, WS2812 indicator, UART console, receiver hub) and
// exposes them plus their event stream.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAL_SLOT_COUNT 6
#define HAL_MAX_KEYS 6
#define HAL_MAX_FRAME 60
#define HAL_MAX_MESSAGE 32
#define HAL_KEY_SIZE 16
#define HAL_LABEL_MAX 32
#define HAL_IDENTITY_REPORT_SIZE 24
#define HAL_BIND_REPORT_SIZE 36
#define HAL_MAX_SOURCES 16

// RouterMsg::MsgType
#define HAL_MSG_USB_INPUT 0
#define HAL_MSG_USB_ATTACHED 1
#define HAL_MSG_USB_DETACHED 2
#define HAL_MSG_USB_ERROR 3
#define HAL_MSG_BLE 4
#define HAL_MSG_BUTTON 5
#define HAL_MSG_COMMAND 6
#define HAL_MSG_RADIO_RX 7
#define HAL_MSG_RADIO_SENT 8
#define HAL_MSG_RECEIVER_ATTACHED 9
#define HAL_MSG_RECEIVER_BIND_RESULT 10

// BleEvent
#define HAL_BLE_STACK_READY 0
#define HAL_BLE_STACK_RESET 1
#define HAL_BLE_ADVERTISING_STOPPED 2
#define HAL_BLE_CONNECTED 3
#define HAL_BLE_DISCONNECTED 4
#define HAL_BLE_ENCRYPTION_CHANGED 5
#define HAL_BLE_PASSKEY_REQUESTED 6
#define HAL_BLE_PASSKEY_DISPLAYED 7
#define HAL_BLE_NUMERIC_COMPARISON 8
#define HAL_BLE_PAIRING_COMPLETE 9
#define HAL_BLE_BOND_STORED 10
#define HAL_BLE_BOND_DELETED 11
#define HAL_BLE_BOND_REJECTED 12
#define HAL_BLE_REPEAT_PAIRING 13
#define HAL_BLE_SUBSCRIBE 14
#define HAL_BLE_CONN_PARAMS_UPDATED 15
#define HAL_BLE_LED_OUTPUT 16
#define HAL_BLE_PROTOCOL_MODE 17
#define HAL_BLE_MTU 18

// ButtonGesture
#define HAL_BUTTON_SHORT 0
#define HAL_BUTTON_LONG_ARMED 1
#define HAL_BUTTON_LONG 2

// indicator::Mode
#define HAL_IND_OFF 0
#define HAL_IND_IDLE_UNPAIRED 1
#define HAL_IND_ADVERTISING 2
#define HAL_IND_PAIRING 3
#define HAL_IND_PASSKEY 4
#define HAL_IND_CONNECTED 5
#define HAL_IND_SWITCHING 6

// ReportKind
#define HAL_REPORT_KEYBOARD 0
#define HAL_REPORT_MOUSE 1
#define HAL_REPORT_CONSUMER 2

// ble::SendResult
#define HAL_SEND_SENT 0
#define HAL_SEND_NO_BUFFERS 1
#define HAL_SEND_NOT_SUBSCRIBED 2
#define HAL_SEND_ERROR 3

typedef struct {
    uint8_t mac[6];
    uint8_t fw_major;
    uint8_t fw_minor;
    bool bound;
    uint8_t router_mac[6];
    uint8_t slot;
    uint8_t channel;
} hal_identity_t;

typedef struct {
    uint8_t router_mac[6];
    uint8_t channel;
    uint8_t slot;
    uint8_t key[HAL_KEY_SIZE];
    uint32_t router_epoch;
} hal_bind_request_t;

typedef struct {
    bool present;
    uint8_t mac[6];
    uint8_t key[HAL_KEY_SIZE];
    uint8_t channel;
    uint8_t tx_level;
} hal_receiver_binding_t;

typedef struct {
    bool paired;
    uint8_t address[6];
    uint32_t generation;
    uint16_t gatt_version;
    bool authenticated;
    bool secure_connections;
    uint8_t key_size;
    uint8_t peer_type;
    uint8_t peer[6];
    uint8_t cccd_count;
    bool receiver;
    uint8_t receiver_mac[6];
    uint8_t receiver_tx_level;
    char label[HAL_LABEL_MAX + 1];
} hal_slot_info_t;

typedef struct {
    uint8_t extra_buttons;
    uint16_t settle_ms;
    uint16_t cooldown_ms;
    uint8_t hot_tap;
    uint8_t hot_double;
    uint8_t hot_hold;
    bool hot_digits;
    bool hot_scroll_lock;
    bool hot_pause;
} hal_config_t;

typedef struct {
    uint8_t source;
    uint8_t device_address;
    uint8_t interface;
    uint16_t vid;
    uint16_t pid;
    bool keyboard;
    bool mouse;
    bool consumer;
    bool led_output;
    bool boot_protocol;
    bool receiver;
    uint32_t reports;
    uint32_t undecoded;
    uint32_t transfer_errors;
    uint32_t led_writes;
    uint32_t led_failures;
} hal_usb_interface_t;

typedef struct {
    uint8_t kind;
    uint8_t modifiers;
    uint8_t keys[HAL_MAX_KEYS];
    uint8_t buttons;
    int32_t x;
    int32_t y;
    int32_t wheel;
    int32_t pan;
    uint16_t consumer;
} hal_outgoing_report_t;

typedef struct {
    bool keyboard_changed;
    uint8_t modifiers;
    uint8_t keys[HAL_MAX_KEYS];
    bool mouse_changed;
    uint8_t buttons;
    int32_t x;
    int32_t y;
    int32_t wheel;
    int32_t pan;
    bool consumer_changed;
    uint16_t consumer;
} hal_pipeline_output_t;

typedef struct {
    int32_t slot;
    bool status;
    bool leds_changed;
    uint8_t leds;
} hal_hub_rx_result_t;

typedef struct {
    uint8_t type;
    uint32_t t_us;
    uint8_t source;

    // DecodedInput
    bool has_keyboard;
    bool keyboard_rollover;
    uint8_t modifiers;
    uint8_t keys[HAL_MAX_KEYS];
    bool has_mouse;
    uint8_t buttons;
    int32_t x;
    int32_t y;
    int32_t wheel;
    int32_t pan;
    bool has_consumer;
    uint16_t consumer;

    // UsbAttachData
    uint8_t device_address;
    uint8_t interface;
    uint16_t vid;
    uint16_t pid;
    bool usb_keyboard;
    bool usb_mouse;
    bool usb_consumer;
    bool usb_led_output;
    bool usb_boot_protocol;

    // BleEventData
    uint8_t ble_type;
    uint16_t conn_handle;
    int32_t status;
    int32_t ble_slot;
    uint32_t value;
    bool flag_a;
    bool flag_b;
    bool flag_c;
    uint8_t key_size;
    uint16_t interval;
    uint16_t latency;
    uint16_t timeout;
    uint8_t peer_type;
    uint8_t peer[6];

    // RadioData
    uint8_t radio_mac[6];
    int8_t rssi;
    bool delivered;
    uint8_t length;
    uint8_t frame[HAL_MAX_FRAME];

    // ReceiverUsbData
    bool identity_ok;
    hal_identity_t identity;
    bool bind_ok;
    int32_t bind_slot;

    uint8_t button;
    char text[192];
} hal_router_event_t;

void hal_router_event_init(void);
bool hal_router_event_wait(hal_router_event_t *out, uint32_t timeout_ms);
uint32_t hal_router_queue_drops(void);
void hal_router_reset_queue_drops(void);

// Runs `task` as the router task: its own core, above everything there but the
// USB host. The caller's task ends; returns only on failure.
void hal_router_task_start(void (*task)(void *));

uint32_t hal_now_ms(void);
uint32_t hal_now_us(void);
int hal_nvs_init(void);
void hal_random_bytes(uint8_t *out, size_t len);

// ---- slot store ------------------------------------------------------------
int hal_slots_init(void);
void hal_slots_install_ble_store(void);
const char *hal_slots_name(int slot);
const char *hal_slots_color_name(int slot);
uint8_t hal_slots_color_index(int slot);
int hal_slots_set_color(int slot, uint8_t color);
void hal_slots_info(int slot, hal_slot_info_t *out);
void hal_slots_paired_flags(uint8_t out[HAL_SLOT_COUNT]);
void hal_slots_set_active(int slot);
int hal_slots_active(void);
void hal_slots_set_pairing_window(int slot);
int hal_slots_pairing_window(void);
int hal_slots_clear(int slot);
int hal_slots_set_gatt_version(int slot, uint16_t version);
int hal_slots_set_label(int slot, const char *label);
int hal_slots_swap(int a, int b);
void hal_slots_receiver_flags(uint8_t out[HAL_SLOT_COUNT]);
void hal_slots_receiver(int slot, hal_receiver_binding_t *out);
int hal_slots_set_receiver(int slot, const hal_receiver_binding_t *binding);
int hal_slots_set_receiver_tx_level(int slot, uint8_t level);
int hal_slots_load_active_slot(void);
int hal_slots_save_active_slot(int slot);
void hal_slots_load_config(hal_config_t *out);
int hal_slots_save_config(const hal_config_t *config);
int hal_slots_factory_reset(void);

// ---- USB host --------------------------------------------------------------
int hal_usb_init(void);
void hal_usb_set_leds(uint8_t boot_leds);
size_t hal_usb_list(hal_usb_interface_t *out, size_t capacity);
int hal_usb_bind_receiver(uint8_t source, const hal_bind_request_t *request);
bool hal_usb_hub_support(void);

// ---- BLE -------------------------------------------------------------------
int hal_ble_init(void);
int hal_ble_apply_identity(const uint8_t address[6], const char *name);
int hal_ble_start_advertising(bool pairing, bool fast);
void hal_ble_stop_advertising(void);
int hal_ble_terminate(uint16_t conn_handle, uint8_t hci_reason);
void hal_ble_configure_pairing(bool keyboard_io);
int hal_ble_inject_passkey(uint16_t conn_handle, uint32_t passkey);
int hal_ble_request_conn_params(uint16_t conn_handle, bool fallback);
void hal_ble_indicate_service_changed(void);
uint8_t hal_ble_send(uint16_t conn_handle, const hal_outgoing_report_t *report);
bool hal_ble_subscribed(uint8_t kind);
void hal_ble_clear_subscriptions(void);
void hal_ble_serial_write_line(const char *line);
bool hal_ble_serial_active(void);
uint32_t hal_ble_serial_drops(void);
void hal_ble_set_device_name(const char *name);
bool hal_ble_boot_protocol(void);

// ---- indicator / console ---------------------------------------------------
int hal_indicator_init(void);
void hal_indicator_set_view(uint8_t mode, int slot);
void hal_indicator_flash_error(void);
int hal_console_init(void);
void hal_console_write_line(const char *line);

// ---- receiver hub ----------------------------------------------------------
int hal_hub_begin(void);
int hal_hub_ensure_radio(void);
bool hal_hub_radio_up(void);
uint32_t hal_hub_epoch(void);
void hal_hub_router_mac(uint8_t out[6]);
void hal_hub_bind(int slot, const hal_receiver_binding_t *binding);
void hal_hub_unbind(int slot);
void hal_hub_swap(int a, int b);
void hal_hub_set_tx_level(int slot, uint8_t level);
bool hal_hub_bound(int slot);
int hal_hub_slot_of(const uint8_t mac[6]);
void hal_hub_select(int slot);
int hal_hub_selected(void);
void hal_hub_apply(const hal_pipeline_output_t *out, uint32_t t_us);
hal_hub_rx_result_t hal_hub_on_radio_rx(const uint8_t mac[6], int8_t rssi, const uint8_t *frame, size_t len,
                                        uint32_t now_ms);
void hal_hub_on_radio_sent(const uint8_t mac[6], bool delivered, uint32_t now_ms, uint32_t t_us);
void hal_hub_note_activity(uint32_t now_ms);
void hal_hub_pump(uint32_t now_ms);
uint32_t hal_hub_next_deadline_ms(uint32_t now_ms);
bool hal_hub_online(int slot, uint32_t now_ms);
uint32_t hal_hub_take_presence_changes(uint32_t now_ms);
int hal_hub_json(char *out, size_t capacity, uint32_t now_ms);
void hal_hub_reset_stats(void);
int hal_hub_stalls_json(char *out, size_t capacity, uint32_t now_ms);
void hal_hub_reset_stalls(void);
void hal_hub_force_rate(uint8_t mbps);
// Times the parts of sealing a frame, back to back; writes JSON.
int hal_bench_json(char *out, size_t capacity);
int hal_hub_telemetry_json(char *out, size_t capacity, uint32_t now_ms, uint32_t since);

#ifdef __cplusplus
}
#endif
