// Receiver hardware shims: TinyUSB HID/CDC, ESP-NOW + AES-CCM, WS2812, NVS.
//
// The receiver's policy lives in Rust (`src/main.rs`, using hidrouter-core).
// This component keeps the C drivers that already work on the board and gives
// Rust a small, queue-based API.

#include "hidrouter_hal.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "driver/gpio.h"
#include "driver/temperature_sensor.h"
#include "driver/uart.h"
#include "dongle_radio.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "router_core/dongle_protocol.hpp"
#include "soc/rtc_cntl_reg.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"

using namespace router;

namespace {

constexpr const char* kTag = "hal";
constexpr uart_port_t kUart = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
constexpr size_t kMaxLine = 190;
constexpr size_t kQueueDepth = 32;

constexpr uint8_t kInstanceKeyboard = 0;
constexpr uint8_t kInstanceMouse = 1;
constexpr uint8_t kInstanceConfig = kInstanceMouse;
constexpr uint8_t kMouseReportId = 1;
constexpr uint8_t kConsumerReportId = 2;

enum : uint8_t { kItfKeyboard = 0, kItfMouse, kItfCdc, kItfCdcData, kItfCount };
static_assert(kItfMouse == dongle::kConfigInterface, "the router looks for this interface number");

// clang-format off
const uint8_t kKeyboardReport[] = {TUD_HID_REPORT_DESC_KEYBOARD()};

const uint8_t kMouseReport[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,        // Generic Desktop / Mouse / Application
    0x85, kMouseReportId,
    0x09, 0x01, 0xA1, 0x00,                    //   Pointer / Physical
    0x05, 0x09, 0x19, 0x01, 0x29, 0x05,        //     Buttons 1-5
    0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x03, 0x81, 0x01,        //     padding
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31,        //     X, Y: 16-bit relative
    0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38,                                //     Wheel
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x05, 0x0C, 0x0A, 0x38, 0x02,              //     AC Pan
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0xC0,
    0xC0,
    TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(kConsumerReportId)),
    0x06, 0x48, 0xFF,                          // Usage Page (vendor 0xFF48)
    0x09, 0x01, 0xA1, 0x01,                    // Usage 1, Collection (Application)
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08,
    0x85, dongle::kIdentityReportId, 0x09, 0x02,
    0x95, dongle::kIdentityReportSize, 0xB1, 0x02,
    0x85, dongle::kBindReportId, 0x09, 0x03,
    0x95, dongle::kBindReportSize, 0xB1, 0x02,
    0x85, dongle::kUnbindReportId, 0x09, 0x04,
    0x95, dongle::kUnbindReportSize, 0xB1, 0x02,
    0xC0,
};

constexpr uint16_t kConfigTotalLength = TUD_CONFIG_DESC_LEN + 2 * TUD_HID_DESC_LEN + TUD_CDC_DESC_LEN;

const uint8_t kConfiguration[] = {
    TUD_CONFIG_DESCRIPTOR(1, kItfCount, 0, kConfigTotalLength, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_HID_DESCRIPTOR(kItfKeyboard, 4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(kKeyboardReport), 0x81, 8, 1),
    TUD_HID_DESCRIPTOR(kItfMouse, 5, HID_ITF_PROTOCOL_MOUSE, sizeof(kMouseReport), 0x82, 16, 1),
    TUD_CDC_DESCRIPTOR(kItfCdc, 7, 0x83, 8, 0x04, 0x84, 64),
};
// clang-format on

const tusb_desc_device_t kDevice = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = dongle::kReceiverVid,
    .idProduct = dongle::kReceiverPid,
    .bcdDevice = 0x0300,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

char g_serial[16] = "000000000000";
const char* g_strings[8] = {
    "\x09\x04", "HID Router", "HID Router Receiver", g_serial, "Keyboard", "Mouse", "Provisioning", "Console",
};

std::atomic<bool> g_mounted{false};
std::atomic<bool> g_suspended{false};
std::atomic<bool> g_remote_wakeup{false};
std::atomic<uint8_t> g_leds{0};
SemaphoreHandle_t g_write_lock = nullptr;

QueueHandle_t g_queue = nullptr;
std::atomic<uint32_t> g_drops{0};

void post_wait(const hal_event_t& event, TickType_t wait) {
    if (g_queue == nullptr || xQueueSend(g_queue, &event, wait) != pdTRUE) {
        g_drops.fetch_add(1);
    }
}

void post(const hal_event_t& event) {
    post_wait(event, 0);
}

void post_simple(uint8_t type) {
    hal_event_t event = {};
    event.type = type;
    event.t_us = static_cast<uint32_t>(esp_timer_get_time());
    post(event);
}

void post_command(const char* line) {
    hal_event_t event = {};
    event.type = HAL_EVT_COMMAND;
    event.t_us = static_cast<uint32_t>(esp_timer_get_time());
    std::snprintf(event.text, sizeof(event.text), "%s", line);
    post_wait(event, pdMS_TO_TICKS(50));
}

// ---- console input ---------------------------------------------------------

struct LineBuffer {
    char line[kMaxLine + 1] = {};
    size_t length = 0;
    bool overflow = false;

    void feed(const uint8_t* data, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const char c = static_cast<char>(data[i]);
            if (c == '\r' || c == '\n') {
                if (overflow) {
                    hal_usb_console_write_line("@{\"evt\":\"console_error\",\"error\":\"line too long\"}");
                } else if (length > 0) {
                    line[length] = '\0';
                    post_command(line);
                }
                length = 0;
                overflow = false;
            } else if (length < kMaxLine) {
                line[length++] = c;
            } else {
                overflow = true;
            }
        }
    }
};

LineBuffer g_cdc_line;

void cdc_rx(int itf, cdcacm_event_t*) {
    uint8_t buf[64];
    size_t n = 0;
    while (tinyusb_cdcacm_read(static_cast<tinyusb_cdcacm_itf_t>(itf), buf, sizeof(buf), &n) == ESP_OK && n > 0) {
        g_cdc_line.feed(buf, n);
    }
}

void uart_reader(void*) {
    LineBuffer line;
    uint8_t chunk[64];
    for (;;) {
        const int n = uart_read_bytes(kUart, chunk, sizeof(chunk), pdMS_TO_TICKS(50));
        if (n > 0) {
            line.feed(chunk, static_cast<size_t>(n));
        }
    }
}

void usb_event(tinyusb_event_t* event, void*) {
    switch (event->id) {
        case TINYUSB_EVENT_ATTACHED:
            g_mounted = true;
            g_suspended = false;
            break;
        case TINYUSB_EVENT_DETACHED:
            g_mounted = false;
            g_suspended = false;
            break;
        case TINYUSB_EVENT_SUSPENDED:
            g_suspended = true;
            g_remote_wakeup = event->suspended.remote_wakeup;
            break;
        case TINYUSB_EVENT_RESUMED:
            g_suspended = false;
            break;
    }
    post_simple(HAL_EVT_USB_STATE);
}

// ---- radio callbacks -------------------------------------------------------

void radio_receive(const uint8_t mac[6], int rssi, const uint8_t* data, size_t len) {
    if (len > HAL_MAX_FRAME) {
        return;
    }
    hal_event_t event = {};
    event.type = HAL_EVT_RADIO_RX;
    event.t_us = static_cast<uint32_t>(esp_timer_get_time());
    std::memcpy(event.mac, mac, 6);
    event.rssi = static_cast<int8_t>(rssi);
    event.length = static_cast<uint8_t>(len);
    std::memcpy(event.frame, data, len);
    post(event);
}

void radio_sent(const uint8_t mac[6], bool delivered) {
    hal_event_t event = {};
    event.type = HAL_EVT_RADIO_SENT;
    event.t_us = static_cast<uint32_t>(esp_timer_get_time());
    std::memcpy(event.mac, mac, 6);
    event.delivered = delivered;
    post(event);
}

dongle_radio::Cipher g_cipher;
dongle_radio::FrameCounter g_counter;

led_strip_handle_t g_strip = nullptr;
std::atomic<bool> g_rgb{true};
temperature_sensor_handle_t g_tsens = nullptr;

}  // namespace

// ---- event queue -----------------------------------------------------------

extern "C" void hal_event_init(void) {
    if (g_queue == nullptr) {
        g_queue = xQueueCreate(kQueueDepth, sizeof(hal_event_t));
    }
}

extern "C" bool hal_event_wait(hal_event_t* out, uint32_t timeout_ms) {
    if (g_queue == nullptr) {
        return false;
    }
    return xQueueReceive(g_queue, out, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

extern "C" uint32_t hal_event_drops(void) {
    return g_drops.load();
}

extern "C" uint32_t hal_now_ms(void) {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

extern "C" uint32_t hal_now_us(void) {
    return static_cast<uint32_t>(esp_timer_get_time());
}

// ---- NVS -------------------------------------------------------------------

extern "C" int hal_nvs_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    return err;
}

extern "C" int hal_nvs_get_blob(const char* ns, const char* key, uint8_t* out, size_t* len) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_blob(handle, key, out, len);
    nvs_close(handle);
    return err;
}

extern "C" int hal_nvs_set_blob(const char* ns, const char* key, const uint8_t* data, size_t len) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, key, data, len);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

extern "C" int hal_nvs_get_u8(const char* ns, const char* key, uint8_t* out) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_u8(handle, key, out);
    nvs_close(handle);
    return err;
}

extern "C" int hal_nvs_set_u8(const char* ns, const char* key, uint8_t value) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

extern "C" int hal_nvs_erase_key(const char* ns, const char* key) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(handle, key);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

// ---- TinyUSB callbacks -----------------------------------------------------

extern "C" uint8_t const* tud_hid_descriptor_report_cb(uint8_t instance) {
    switch (instance) {
        case kInstanceKeyboard:
            return kKeyboardReport;
        default:
            return kMouseReport;
    }
}

extern "C" uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                                          uint8_t* buffer, uint16_t reqlen) {
    if (instance != kInstanceConfig || report_type != HID_REPORT_TYPE_FEATURE ||
        report_id != dongle::kIdentityReportId) {
        return 0;
    }
    return hal_rs_identity(buffer, reqlen);
}

extern "C" void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                                      uint8_t const* buffer, uint16_t bufsize) {
    if (instance == kInstanceKeyboard && report_type == HID_REPORT_TYPE_OUTPUT && bufsize >= 1) {
        g_leds = buffer[0];
        post_simple(HAL_EVT_USB_STATE);
        return;
    }
    if (instance != kInstanceConfig || report_type != HID_REPORT_TYPE_FEATURE) {
        return;
    }
    if (report_id == dongle::kBindReportId) {
        dongle::BindRequest request;
        if (dongle::decode_bind(buffer, bufsize, &request)) {
            hal_event_t event = {};
            event.type = HAL_EVT_BIND;
            event.t_us = static_cast<uint32_t>(esp_timer_get_time());
            std::memcpy(event.bind.router_mac, request.router_mac, 6);
            event.bind.channel = request.channel;
            event.bind.slot = request.slot;
            std::memcpy(event.bind.key, request.key, HAL_KEY_SIZE);
            event.bind.router_epoch = request.router_epoch;
            std::snprintf(event.via, sizeof(event.via), "usb");
            post_wait(event, pdMS_TO_TICKS(50));
        }
        std::memset(&request, 0, sizeof(request));
    } else if (report_id == dongle::kUnbindReportId && dongle::decode_unbind_request(buffer, bufsize)) {
        hal_event_t event = {};
        event.type = HAL_EVT_UNBIND;
        event.t_us = static_cast<uint32_t>(esp_timer_get_time());
        std::snprintf(event.via, sizeof(event.via), "usb");
        post_wait(event, pdMS_TO_TICKS(50));
    }
}

extern "C" void tud_hid_report_complete_cb(uint8_t, uint8_t const*, uint16_t) {}

// ---- USB public ------------------------------------------------------------

extern "C" int hal_usb_init(const char* serial) {
    std::snprintf(g_serial, sizeof(g_serial), "%s", serial);
    g_write_lock = xSemaphoreCreateMutex();
    if (g_write_lock == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    if (!uart_is_driver_installed(kUart)) {
        const esp_err_t err = uart_driver_install(kUart, 1024, 4096, 0, nullptr, 0);
        if (err != ESP_OK) {
            return err;
        }
    }

    tinyusb_config_t config = TINYUSB_DEFAULT_CONFIG(&usb_event, nullptr);
    config.task = TINYUSB_TASK_CUSTOM(4096, 12, 1);
    config.descriptor.device = &kDevice;
    config.descriptor.string = g_strings;
    config.descriptor.string_count = sizeof(g_strings) / sizeof(g_strings[0]);
    config.descriptor.full_speed_config = kConfiguration;
    esp_err_t err = tinyusb_driver_install(&config);
    if (err != ESP_OK) {
        return err;
    }
    tinyusb_config_cdcacm_t cdc = {};
    cdc.cdc_port = TINYUSB_CDC_ACM_0;
    cdc.callback_rx = &cdc_rx;
    err = tinyusb_cdcacm_init(&cdc);
    if (err != ESP_OK) {
        return err;
    }
    if (xTaskCreatePinnedToCore(&uart_reader, "uart_console", 3072, nullptr, 3, nullptr, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

extern "C" bool hal_usb_send_keyboard(uint8_t modifiers, const uint8_t keys[6]) {
    if (!tud_hid_n_ready(kInstanceKeyboard)) {
        return false;
    }
    return tud_hid_n_keyboard_report(kInstanceKeyboard, 0, modifiers, keys);
}

extern "C" bool hal_usb_send_mouse(uint8_t buttons, int16_t x, int16_t y, int8_t wheel, int8_t pan) {
    if (!tud_hid_n_ready(kInstanceMouse)) {
        return false;
    }
    if (tud_hid_n_get_protocol(kInstanceMouse) == HID_PROTOCOL_BOOT) {
        const uint8_t report[3] = {static_cast<uint8_t>(buttons & 0x07), static_cast<uint8_t>(x),
                                   static_cast<uint8_t>(y)};
        return tud_hid_n_report(kInstanceMouse, 0, report, sizeof(report));
    }
    const uint8_t report[7] = {
        buttons,
        static_cast<uint8_t>(x & 0xFF),
        static_cast<uint8_t>((x >> 8) & 0xFF),
        static_cast<uint8_t>(y & 0xFF),
        static_cast<uint8_t>((y >> 8) & 0xFF),
        static_cast<uint8_t>(wheel),
        static_cast<uint8_t>(pan),
    };
    return tud_hid_n_report(kInstanceMouse, kMouseReportId, report, sizeof(report));
}

extern "C" bool hal_usb_send_consumer(uint16_t usage) {
    if (tud_hid_n_get_protocol(kInstanceMouse) == HID_PROTOCOL_BOOT) {
        return true;
    }
    if (!tud_hid_n_ready(kInstanceMouse)) {
        return false;
    }
    const uint8_t report[2] = {static_cast<uint8_t>(usage & 0xFF), static_cast<uint8_t>(usage >> 8)};
    return tud_hid_n_report(kInstanceMouse, kConsumerReportId, report, sizeof(report));
}

extern "C" int32_t hal_usb_mouse_limit(void) {
    return tud_hid_n_get_protocol(kInstanceMouse) == HID_PROTOCOL_BOOT ? 127 : 32767;
}

extern "C" bool hal_usb_mounted(void) {
    return g_mounted;
}

extern "C" bool hal_usb_suspended(void) {
    return g_suspended;
}

extern "C" bool hal_usb_remote_wakeup_allowed(void) {
    return g_remote_wakeup;
}

extern "C" uint8_t hal_usb_leds(void) {
    return g_leds;
}

extern "C" bool hal_usb_wake_host(void) {
    return g_suspended && g_remote_wakeup && tinyusb_remote_wakeup() == ESP_OK;
}

extern "C" void hal_usb_console_write_line(const char* line) {
    const size_t length = std::strlen(line);
    if (g_write_lock == nullptr) {
        return;
    }
    xSemaphoreTake(g_write_lock, portMAX_DELAY);
    uart_write_bytes(kUart, line, length);
    uart_write_bytes(kUart, "\n", 1);
    if (tud_mounted()) {
        if (tud_cdc_n_write_available(0) < length + 1) {
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(20));
        }
        tud_cdc_n_write(0, line, length);
        tud_cdc_n_write_char(0, '\n');
        tud_cdc_n_write_flush(0);
    }
    xSemaphoreGive(g_write_lock);
}

extern "C" void hal_usb_reboot_to_download_mode(void) {
    hal_usb_console_write_line("@{\"evt\":\"download_mode\"}");
    vTaskDelay(pdMS_TO_TICKS(100));
    tinyusb_driver_uninstall();
    CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG,
                        RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE);
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}

// ---- radio -----------------------------------------------------------------

extern "C" int hal_radio_start(uint8_t channel) {
    return dongle_radio::start(channel, &radio_receive, &radio_sent);
}

extern "C" bool hal_radio_started(void) {
    return dongle_radio::started();
}

extern "C" uint8_t hal_radio_channel(void) {
    return dongle_radio::channel();
}

extern "C" int hal_radio_set_channel(uint8_t channel) {
    return dongle_radio::set_channel(channel);
}

extern "C" int hal_radio_add_peer(const uint8_t mac[6]) {
    return dongle_radio::add_peer(mac);
}

extern "C" int hal_radio_send(const uint8_t mac[6], const uint8_t* frame, size_t len) {
    return dongle_radio::send(mac, frame, len);
}

extern "C" int hal_radio_set_power_save(bool on, uint16_t interval_ms, uint16_t window_ms) {
    return dongle_radio::set_power_save(on, interval_ms, window_ms);
}

extern "C" int hal_radio_set_tx_power(int dbm) {
    return dongle_radio::set_tx_power(dbm);
}

extern "C" void hal_radio_station_mac(uint8_t out[6]) {
    dongle_radio::station_mac(out);
}

// ---- frame numbering / AES-CCM ---------------------------------------------

extern "C" int hal_counter_begin(const char* nvs_namespace) {
    return g_counter.begin(nvs_namespace);
}

extern "C" uint32_t hal_counter_epoch(void) {
    return g_counter.epoch();
}

extern "C" hal_header_t hal_counter_next(uint8_t direction) {
    const dongle::Header header = g_counter.next(static_cast<dongle::Direction>(direction));
    hal_header_t out;
    out.direction = static_cast<uint8_t>(header.direction);
    out.epoch = header.epoch;
    out.counter = header.counter;
    return out;
}

extern "C" bool hal_cipher_set_key(const uint8_t key[HAL_KEY_SIZE]) {
    return g_cipher.set_key(key);
}

extern "C" void hal_cipher_clear(void) {
    g_cipher.clear();
}

extern "C" size_t hal_cipher_seal(hal_header_t header, const uint8_t* msg, size_t len, uint8_t* frame, size_t cap) {
    dongle::Header h;
    h.direction = static_cast<dongle::Direction>(header.direction);
    h.epoch = header.epoch;
    h.counter = header.counter;
    return g_cipher.seal(h, msg, len, frame, cap);
}

extern "C" bool hal_cipher_open(const uint8_t* frame, size_t len, hal_header_t* header, uint8_t* msg, size_t cap,
                                size_t* msg_len) {
    dongle::Header h;
    if (!g_cipher.open(frame, len, &h, msg, cap, msg_len)) {
        return false;
    }
    header->direction = static_cast<uint8_t>(h.direction);
    header->epoch = h.epoch;
    header->counter = h.counter;
    return true;
}

// ---- LED / button / temperature --------------------------------------------

extern "C" int hal_led_init(void) {
    nvs_handle_t handle;
    if (nvs_open("hidrx", NVS_READONLY, &handle) == ESP_OK) {
        uint8_t rgb = 1;
        if (nvs_get_u8(handle, "led_rgb", &rgb) == ESP_OK) {
            g_rgb = rgb != 0;
        }
        nvs_close(handle);
    }

    gpio_config_t button = {};
    button.pin_bit_mask = 1ULL << GPIO_NUM_0;
    button.mode = GPIO_MODE_INPUT;
    button.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&button);

    led_strip_config_t strip_config = {};
    strip_config.strip_gpio_num = GPIO_NUM_21;
    strip_config.max_leds = 1;
    strip_config.led_model = LED_MODEL_WS2812;
    strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    led_strip_rmt_config_t rmt_config = {};
    rmt_config.resolution_hz = 10 * 1000 * 1000;
    if (led_strip_new_rmt_device(&strip_config, &rmt_config, &g_strip) == ESP_OK) {
        led_strip_clear(g_strip);
        return ESP_OK;
    }
    g_strip = nullptr;
    return ESP_FAIL;
}

extern "C" void hal_led_set(uint8_t r, uint8_t g, uint8_t b) {
    if (g_strip == nullptr) {
        return;
    }
    if (g_rgb) {
        led_strip_set_pixel(g_strip, 0, g, r, b);
    } else {
        led_strip_set_pixel(g_strip, 0, r, g, b);
    }
    led_strip_refresh(g_strip);
}

extern "C" void hal_led_set_rgb_order(bool rgb) {
    g_rgb = rgb;
    nvs_handle_t handle;
    if (nvs_open("hidrx", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_u8(handle, "led_rgb", rgb ? 1 : 0);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

extern "C" bool hal_button_pressed(void) {
    return gpio_get_level(GPIO_NUM_0) == 0;
}

extern "C" int hal_temp_init(void) {
    temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&config, &g_tsens) != ESP_OK) {
        g_tsens = nullptr;
        return ESP_FAIL;
    }
    if (temperature_sensor_enable(g_tsens) != ESP_OK) {
        g_tsens = nullptr;
        return ESP_FAIL;
    }
    return ESP_OK;
}

extern "C" int32_t hal_temp_celsius(void) {
    float celsius = 0;
    if (g_tsens != nullptr && temperature_sensor_get_celsius(g_tsens, &celsius) == ESP_OK) {
        return static_cast<int32_t>(celsius + 0.5f);
    }
    return dongle::kNoTemperature;
}
