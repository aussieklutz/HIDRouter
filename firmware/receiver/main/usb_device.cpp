#include "usb_device.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "receiver.hpp"
#include "router_core/dongle_protocol.hpp"
#include "soc/rtc_cntl_reg.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"

namespace receiver::usb {

namespace {

constexpr const char* kTag = "usb";
constexpr uart_port_t kUart = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
constexpr size_t kMaxLine = 190;

constexpr uint8_t kInstanceKeyboard = 0;
constexpr uint8_t kInstanceMouse = 1;
constexpr uint8_t kInstanceConfig = kInstanceMouse;  // provisioning rides on the mouse interface
constexpr uint8_t kMouseReportId = 1;
constexpr uint8_t kConsumerReportId = 2;

// The S3's USB controller has only 4 IN endpoints besides EP0 (keyboard, mouse, CDC notify,
// CDC data), so the provisioning feature reports share the mouse interface as a second
// top-level collection instead of having their own.
enum : uint8_t { kItfKeyboard = 0, kItfMouse, kItfCdc, kItfCdcData, kItfCount };
static_assert(kItfMouse == router::dongle::kConfigInterface, "the router looks for this interface number");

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
    0x85, router::dongle::kIdentityReportId, 0x09, 0x02,
    0x95, router::dongle::kIdentityReportSize, 0xB1, 0x02,
    0x85, router::dongle::kBindReportId, 0x09, 0x03,
    0x95, router::dongle::kBindReportSize, 0xB1, 0x02,
    0x85, router::dongle::kUnbindReportId, 0x09, 0x04,
    0x95, router::dongle::kUnbindReportSize, 0xB1, 0x02,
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
    .bDeviceClass = TUSB_CLASS_MISC,  // composite with an IAD (CDC)
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = router::dongle::kReceiverVid,
    .idProduct = router::dongle::kReceiverPid,
    .bcdDevice = 0x0300,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

char g_serial[16] = "000000000000";
const char* g_strings[8] = {
    "\x09\x04",  // English (US)
    "HID Router",
    "HID Router Receiver",
    g_serial,
    "Keyboard",
    "Mouse",
    "Provisioning",  // unused: provisioning shares the mouse interface
    "Console",
};

std::atomic<bool> g_mounted{false};
std::atomic<bool> g_suspended{false};
std::atomic<bool> g_remote_wakeup{false};
std::atomic<uint8_t> g_leds{0};
SemaphoreHandle_t g_write_lock = nullptr;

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
    notify(Wake::kUsbState);
}

// ---- console input ----------------------------------------------------------------

struct LineBuffer {
    char line[kMaxLine + 1] = {};
    size_t length = 0;
    bool overflow = false;

    void feed(const uint8_t* data, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const char c = static_cast<char>(data[i]);
            if (c == '\r' || c == '\n') {
                if (overflow) {
                    console_write_line("@{\"evt\":\"console_error\",\"error\":\"line too long\"}");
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

int log_vprintf(const char* fmt, va_list args) {
    char line[200];
    const int n = vsnprintf(line, sizeof(line), fmt, args);
    if (n > 0 && g_write_lock != nullptr) {
        xSemaphoreTake(g_write_lock, portMAX_DELAY);
        uart_write_bytes(kUart, line, static_cast<size_t>(n) < sizeof(line) ? n : sizeof(line) - 1);
        xSemaphoreGive(g_write_lock);
    }
    return n;
}

}  // namespace

// ---- TinyUSB HID callbacks (TinyUSB task) ---------------------------------------------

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
        report_id != router::dongle::kIdentityReportId) {
        return 0;
    }
    const router::dongle::Identity id = identity();
    return static_cast<uint16_t>(router::dongle::encode_identity(id, buffer, reqlen));
}

extern "C" void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                                      uint8_t const* buffer, uint16_t bufsize) {
    if (instance == kInstanceKeyboard && report_type == HID_REPORT_TYPE_OUTPUT && bufsize >= 1) {
        g_leds = buffer[0];
        notify(Wake::kUsbState);
        return;
    }
    if (instance != kInstanceConfig || report_type != HID_REPORT_TYPE_FEATURE) {
        return;
    }
    if (report_id == router::dongle::kBindReportId) {
        router::dongle::BindRequest request;
        if (router::dongle::decode_bind(buffer, bufsize, &request)) {
            post_bind(request, "usb");
        }
        std::memset(&request, 0, sizeof(request));
    } else if (report_id == router::dongle::kUnbindReportId && router::dongle::decode_unbind_request(buffer, bufsize)) {
        post_unbind("usb");
    }
}

extern "C" void tud_hid_report_complete_cb(uint8_t, uint8_t const*, uint16_t) {
    notify(Wake::kUsbReady);
}

// ---- public -------------------------------------------------------------------------

esp_err_t init(const char* serial) {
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
    esp_log_set_vprintf(&log_vprintf);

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

bool send_keyboard(const router::KeyboardState& keyboard) {
    if (!tud_hid_n_ready(kInstanceKeyboard)) {
        return false;
    }
    return tud_hid_n_keyboard_report(kInstanceKeyboard, 0, keyboard.modifiers, keyboard.keys.data());
}

bool send_mouse(const router::dongle::MouseOut& m) {
    if (!tud_hid_n_ready(kInstanceMouse)) {
        return false;
    }
    if (tud_hid_n_get_protocol(kInstanceMouse) == HID_PROTOCOL_BOOT) {
        // Boot mouse: buttons, X, Y as 8-bit, no report ID (the caller clamped to 127).
        const uint8_t report[3] = {static_cast<uint8_t>(m.buttons & 0x07), static_cast<uint8_t>(m.x),
                                   static_cast<uint8_t>(m.y)};
        return tud_hid_n_report(kInstanceMouse, 0, report, sizeof(report));
    }
    const uint8_t report[7] = {
        m.buttons,
        static_cast<uint8_t>(m.x & 0xFF),
        static_cast<uint8_t>((m.x >> 8) & 0xFF),
        static_cast<uint8_t>(m.y & 0xFF),
        static_cast<uint8_t>((m.y >> 8) & 0xFF),
        static_cast<uint8_t>(m.wheel),
        static_cast<uint8_t>(m.pan),
    };
    return tud_hid_n_report(kInstanceMouse, kMouseReportId, report, sizeof(report));
}

bool send_consumer(uint16_t usage) {
    if (tud_hid_n_get_protocol(kInstanceMouse) == HID_PROTOCOL_BOOT) {
        return true;  // no consumer page in boot protocol: drop it
    }
    if (!tud_hid_n_ready(kInstanceMouse)) {
        return false;
    }
    const uint8_t report[2] = {static_cast<uint8_t>(usage & 0xFF), static_cast<uint8_t>(usage >> 8)};
    return tud_hid_n_report(kInstanceMouse, kConsumerReportId, report, sizeof(report));
}

int32_t mouse_limit() {
    return tud_hid_n_get_protocol(kInstanceMouse) == HID_PROTOCOL_BOOT ? 127 : 32767;
}

bool mounted() {
    return g_mounted;
}

bool suspended() {
    return g_suspended;
}

bool remote_wakeup_allowed() {
    return g_remote_wakeup;
}

uint8_t leds() {
    return g_leds;
}

bool wake_host() {
    return g_suspended && g_remote_wakeup && tinyusb_remote_wakeup() == ESP_OK;
}

void console_write_line(const char* line) {
    const size_t length = std::strlen(line);
    if (g_write_lock == nullptr) {
        return;
    }
    xSemaphoreTake(g_write_lock, portMAX_DELAY);
    uart_write_bytes(kUart, line, length);
    uart_write_bytes(kUart, "\n", 1);
    // Not tud_cdc_n_connected(): the tooling keeps DTR inactive (as for the UART
    // boards). Without DTR TinyUSB makes the TX FIFO overwritable, so an unread
    // port only loses old lines. tud_cdc_n_write rather than
    // tinyusb_cdcacm_write_queue, which truncates a line to the free space; the
    // FIFO (CONFIG_TINYUSB_CDC_TX_BUFSIZE) holds the longest reply.
    if (tud_mounted()) {
        if (tud_cdc_n_write_available(0) < length + 1) {
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(20));  // let a reading host drain it
        }
        tud_cdc_n_write(0, line, length);
        tud_cdc_n_write_char(0, '\n');
        tud_cdc_n_write_flush(0);
    }
    xSemaphoreGive(g_write_lock);
}

void reboot_to_download_mode() {
    console_write_line("@{\"evt\":\"download_mode\"}");
    vTaskDelay(pdMS_TO_TICKS(100));
    tinyusb_driver_uninstall();
    // Hand the USB pins back to the USB-Serial-JTAG controller the ROM uses for
    // download mode; these RTC registers survive the restart.
    CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG,
                        RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE);
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}

}  // namespace receiver::usb
