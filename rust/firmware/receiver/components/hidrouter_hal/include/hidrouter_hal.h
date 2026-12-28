#pragma once

// C surface of the receiver hardware drivers. The receiver application lives in
// Rust; this component keeps the proven TinyUSB, ESP-NOW/AES-CCM and WS2812
// drivers and exposes them as a small C API. The header is also the bindgen
// input for the Rust side, so it must stay self-contained.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAL_MAX_FRAME 60
#define HAL_MAX_MESSAGE 32
#define HAL_KEY_SIZE 16
#define HAL_BIND_REPORT_SIZE 36
#define HAL_IDENTITY_REPORT_SIZE 24

#define HAL_EVT_RADIO_RX 0
#define HAL_EVT_RADIO_SENT 1
#define HAL_EVT_USB_STATE 2
#define HAL_EVT_BIND 3
#define HAL_EVT_UNBIND 4
#define HAL_EVT_COMMAND 5

typedef struct {
    uint8_t direction;
    uint32_t epoch;
    uint32_t counter;
} hal_header_t;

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
    uint8_t type;
    uint32_t t_us;
    uint8_t mac[6];
    int8_t rssi;
    bool delivered;
    uint8_t length;
    uint8_t frame[HAL_MAX_FRAME];
    hal_bind_request_t bind;
    char via[8];
    char text[192];
} hal_event_t;

void hal_event_init(void);
bool hal_event_wait(hal_event_t *out, uint32_t timeout_ms);
uint32_t hal_event_drops(void);

// ---- NVS -------------------------------------------------------------------
int hal_nvs_init(void);
int hal_nvs_get_blob(const char *ns, const char *key, uint8_t *out, size_t *len);
int hal_nvs_set_blob(const char *ns, const char *key, const uint8_t *data, size_t len);
int hal_nvs_get_u8(const char *ns, const char *key, uint8_t *out);
int hal_nvs_set_u8(const char *ns, const char *key, uint8_t value);
int hal_nvs_erase_key(const char *ns, const char *key);

uint32_t hal_now_ms(void);
uint32_t hal_now_us(void);

// Implemented in Rust: encodes the current identity report. Called from the
// TinyUSB task on GET_REPORT.
uint16_t hal_rs_identity(uint8_t *out, uint16_t cap);

// ---- USB device (TinyUSB HID + CDC) ----------------------------------------
int hal_usb_init(const char *serial);
bool hal_usb_send_keyboard(uint8_t modifiers, const uint8_t keys[6]);
bool hal_usb_send_mouse(uint8_t buttons, int16_t x, int16_t y, int8_t wheel, int8_t pan);
bool hal_usb_send_consumer(uint16_t usage);
int32_t hal_usb_mouse_limit(void);
bool hal_usb_mounted(void);
bool hal_usb_suspended(void);
bool hal_usb_remote_wakeup_allowed(void);
uint8_t hal_usb_leds(void);
bool hal_usb_wake_host(void);
void hal_usb_console_write_line(const char *line);
void hal_usb_reboot_to_download_mode(void);

// ---- ESP-NOW radio ---------------------------------------------------------
int hal_radio_start(uint8_t channel);
bool hal_radio_started(void);
uint8_t hal_radio_channel(void);
int hal_radio_set_channel(uint8_t channel);
int hal_radio_add_peer(const uint8_t mac[6]);
int hal_radio_send(const uint8_t mac[6], const uint8_t *frame, size_t len);
int hal_radio_set_power_save(bool on, uint16_t interval_ms, uint16_t window_ms);
int hal_radio_set_tx_power(int dbm);
void hal_radio_station_mac(uint8_t out[6]);

// ---- Frame numbering and AES-128-CCM --------------------------------------
int hal_counter_begin(const char *nvs_namespace);
uint32_t hal_counter_epoch(void);
hal_header_t hal_counter_next(uint8_t direction);

bool hal_cipher_set_key(const uint8_t key[HAL_KEY_SIZE]);
void hal_cipher_clear(void);
size_t hal_cipher_seal(hal_header_t header, const uint8_t *msg, size_t len, uint8_t *frame, size_t cap);
bool hal_cipher_open(const uint8_t *frame, size_t len, hal_header_t *header, uint8_t *msg, size_t cap,
                     size_t *msg_len);

// ---- LED / button / temperature -------------------------------------------
int hal_led_init(void);
void hal_led_set(uint8_t r, uint8_t g, uint8_t b);
void hal_led_set_rgb_order(bool rgb);
bool hal_button_pressed(void);
int hal_temp_init(void);
int32_t hal_temp_celsius(void);

#ifdef __cplusplus
}
#endif
