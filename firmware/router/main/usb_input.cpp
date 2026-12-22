#include "usb_input.hpp"

#include <atomic>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "router.hpp"
#include "router_core/hid_descriptor.hpp"
#include "router_core/input_pipeline.hpp"
#include "usb/hid_host.h"
#include "usb/usb_host.h"

namespace router::usb {

namespace {

constexpr const char* kTag = "usb";
constexpr int kMaxSources = InputPipeline::kInjectedSource;  // last ID is reserved for injection
constexpr size_t kMaxReport = 64;
constexpr uint32_t kLedBackoffUs = 10 * 1000 * 1000;
constexpr uint8_t kLedMaxFailures = 3;

struct Source {
    bool used = false;
    bool closing = false;
    bool led_busy = false;
    hid_host_device_handle_t handle = nullptr;
    HidDescriptor descriptor;
    uint8_t device_address = 0;
    uint8_t interface = 0;
    uint16_t vid = 0;
    uint16_t pid = 0;
    bool boot_protocol = false;
    bool receiver = false;         // any interface of a HID Router receiver
    bool receiver_config = false;  // its provisioning interface
    bool setup_pending = false;    // connected; the worker has not set it up yet
    hid_host_dev_params_t params = {};
    uint32_t reports = 0;
    uint32_t undecoded = 0;
    uint32_t transfer_errors = 0;
    uint32_t led_writes = 0;
    uint32_t led_failures = 0;
    uint8_t led_consecutive_failures = 0;
    int64_t led_retry_after_us = 0;
    uint8_t led_sent = 0xFF;
};

Source g_sources[kMaxSources];
SemaphoreHandle_t g_lock = nullptr;
TaskHandle_t g_led_task = nullptr;
std::atomic<uint8_t> g_leds{0};

// One pending receiver bind; the worker task performs it.
struct BindJob {
    bool pending = false;
    uint8_t source = 0;
    dongle::BindRequest request;
};
BindJob g_bind_job;

void post_attach(MsgType type, int index) {
    RouterMsg msg;
    msg.type = type;
    msg.t_us = static_cast<uint32_t>(esp_timer_get_time());
    msg.source = static_cast<uint8_t>(index);
    const Source& s = g_sources[index];
    msg.usb.source = static_cast<uint8_t>(index);
    msg.usb.device_address = s.device_address;
    msg.usb.interface = s.interface;
    msg.usb.vid = s.vid;
    msg.usb.pid = s.pid;
    msg.usb.keyboard = s.descriptor.has_keyboard();
    msg.usb.mouse = s.descriptor.has_mouse();
    msg.usb.consumer = s.descriptor.has_consumer();
    msg.usb.led_output = s.descriptor.has_led_output();
    msg.usb.boot_protocol = s.boot_protocol;
    post(msg);
}

void interface_event(hid_host_device_handle_t handle, const hid_host_interface_event_t event, void* arg) {
    const int index = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    if (index < 0 || index >= kMaxSources) {
        return;
    }
    Source& s = g_sources[index];
    switch (event) {
        case HID_HOST_INTERFACE_EVENT_INPUT_REPORT: {
            uint8_t data[kMaxReport];
            size_t length = 0;
            if (hid_host_device_get_raw_input_report_data(handle, data, sizeof(data), &length) != ESP_OK) {
                return;
            }
            ++s.reports;
            RouterMsg msg;
            msg.type = MsgType::kUsbInput;
            msg.t_us = static_cast<uint32_t>(esp_timer_get_time());
            msg.source = static_cast<uint8_t>(index);
            if (!s.descriptor.decode_input(data, length, &msg.input) ||
                !(msg.input.has_keyboard || msg.input.has_mouse || msg.input.has_consumer)) {
                ++s.undecoded;
                return;
            }
            post(msg);
            return;
        }
        case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR: {
            ++s.transfer_errors;
            RouterMsg msg;
            msg.type = MsgType::kUsbError;
            msg.source = static_cast<uint8_t>(index);
            post(msg);
            return;
        }
        case HID_HOST_INTERFACE_EVENT_DISCONNECTED: {
            xSemaphoreTake(g_lock, portMAX_DELAY);
            s.closing = true;
            xSemaphoreGive(g_lock);
            // Never close a handle the LED worker is using.
            for (int i = 0; i < 600; ++i) {
                xSemaphoreTake(g_lock, portMAX_DELAY);
                const bool busy = s.led_busy;
                xSemaphoreGive(g_lock);
                if (!busy) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            hid_host_device_close(handle);
            post_attach(MsgType::kUsbDetached, index);
            xSemaphoreTake(g_lock, portMAX_DELAY);
            s = Source{};
            xSemaphoreGive(g_lock);
            ESP_LOGI(kTag, "source %d detached", index);
            return;
        }
        default:
            return;
    }
}

bool read_identity(hid_host_device_handle_t handle, dongle::Identity* out) {
    uint8_t buf[1 + dongle::kIdentityReportSize] = {};
    size_t length = sizeof(buf);
    if (hid_class_request_get_report(handle, HID_REPORT_TYPE_FEATURE, dongle::kIdentityReportId, buf, &length) !=
        ESP_OK) {
        return false;
    }
    // With report IDs the data stage starts with the ID.
    const bool prefixed = length == sizeof(buf) && buf[0] == dongle::kIdentityReportId;
    return dongle::decode_identity(prefixed ? buf + 1 : buf, prefixed ? length - 1 : length, out);
}

void post_receiver(MsgType type, int index, bool identity_ok, const dongle::Identity& identity, bool bind_ok,
                   int slot) {
    RouterMsg msg;
    msg.type = type;
    msg.t_us = static_cast<uint32_t>(esp_timer_get_time());
    msg.source = static_cast<uint8_t>(index);
    msg.receiver.source = static_cast<uint8_t>(index);
    msg.receiver.identity_ok = identity_ok;
    msg.receiver.identity = identity;
    msg.receiver.bind_ok = bind_ok;
    msg.receiver.slot = slot;
    post(msg);
}

int allocate_source() {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    int found = -1;
    for (int i = 0; i < kMaxSources; ++i) {
        if (!g_sources[i].used) {
            g_sources[i] = Source{};
            g_sources[i].used = true;
            found = i;
            break;
        }
    }
    xSemaphoreGive(g_lock);
    return found;
}

// Runs on the HID driver's task. Control transfers complete on that same task,
// so nothing here may issue one (that includes the lazily fetched report
// descriptor): the worker sets the interface up (setup_source).
void driver_event(hid_host_device_handle_t handle, const hid_host_driver_event_t event, void* arg) {
    (void)arg;
    if (event != HID_HOST_DRIVER_EVENT_CONNECTED) {
        return;
    }
    hid_host_dev_params_t params = {};
    if (hid_host_device_get_params(handle, &params) != ESP_OK) {
        return;
    }
    const int index = allocate_source();
    if (index < 0) {
        ESP_LOGW(kTag, "no free source for addr=%u iface=%u", params.addr, params.iface_num);
        return;
    }
    xSemaphoreTake(g_lock, portMAX_DELAY);
    Source& s = g_sources[index];
    s.handle = handle;
    s.params = params;
    s.device_address = params.addr;
    s.interface = params.iface_num;
    s.setup_pending = true;
    xSemaphoreGive(g_lock);
    if (g_led_task != nullptr) {
        xTaskNotifyGive(g_led_task);
    }
}

// Worker task. Called with s.led_busy set, so a disconnect waits for it.
void setup_source(int index) {
    Source& s = g_sources[index];
    hid_host_device_handle_t handle = s.handle;
    hid_host_device_config_t config = {};
    config.callback = &interface_event;
    config.callback_arg = reinterpret_cast<void*>(static_cast<intptr_t>(index));
    if (hid_host_device_open(handle, &config) != ESP_OK) {
        ESP_LOGW(kTag, "open failed addr=%u iface=%u", s.params.addr, s.params.iface_num);
        xSemaphoreTake(g_lock, portMAX_DELAY);
        s = Source{};
        xSemaphoreGive(g_lock);
        return;
    }

    hid_host_dev_info_t info = {};
    if (hid_host_get_device_info(handle, &info) == ESP_OK) {
        s.vid = info.VID;
        s.pid = info.PID;
    }

    if (s.vid == dongle::kReceiverVid && s.pid == dongle::kReceiverPid) {
        // A receiver being provisioned. Its keyboard and mouse would echo our
        // own output back as input, so only the provisioning interface is used.
        s.receiver = true;
        s.receiver_config = s.params.iface_num == dongle::kConfigInterface;
        ESP_LOGI(kTag, "source %d: receiver addr=%u iface=%u%s", index, s.params.addr, s.params.iface_num,
                 s.receiver_config ? " (provisioning)" : " (ignored)");
        if (s.receiver_config) {
            dongle::Identity identity;
            const bool ok = read_identity(handle, &identity);
            post_receiver(MsgType::kReceiverAttached, index, ok, identity, false, -1);
        }
        return;
    }

    size_t descriptor_length = 0;
    const uint8_t* descriptor = hid_host_get_report_descriptor(handle, &descriptor_length);
    const bool parsed = descriptor != nullptr && descriptor_length > 0 && s.descriptor.parse(descriptor, descriptor_length) &&
                        (s.descriptor.has_keyboard() || s.descriptor.has_mouse() || s.descriptor.has_consumer());
    const bool boot_interface = s.params.sub_class == HID_SUBCLASS_BOOT_INTERFACE;
    if (!parsed && boot_interface &&
        (s.params.proto == HID_PROTOCOL_KEYBOARD || s.params.proto == HID_PROTOCOL_MOUSE)) {
        // Descriptor unusable: fall back to the fixed boot report format.
        if (hid_class_request_set_protocol(handle, HID_REPORT_PROTOCOL_BOOT) == ESP_OK) {
            s.boot_protocol = true;
            if (s.params.proto == HID_PROTOCOL_KEYBOARD) {
                s.descriptor.parse(kBootKeyboardDescriptor, kBootKeyboardDescriptorSize);
            } else {
                s.descriptor.parse(kBootMouseDescriptor, kBootMouseDescriptorSize);
            }
        }
    }
    if (s.descriptor.has_keyboard()) {
        // Report on change only; some keyboards default to a 500 ms repeat.
        // Devices may STALL this request; that is harmless.
        hid_class_request_set_idle(handle, 0, 0);
    }

    if (hid_host_device_start(handle) != ESP_OK) {
        ESP_LOGW(kTag, "start failed addr=%u iface=%u", s.params.addr, s.params.iface_num);
    }
    ESP_LOGI(kTag, "source %d: addr=%u iface=%u vid=%04x pid=%04x kbd=%d mouse=%d consumer=%d led=%d boot=%d", index,
             s.device_address, s.interface, s.vid, s.pid, s.descriptor.has_keyboard(), s.descriptor.has_mouse(),
             s.descriptor.has_consumer(), s.descriptor.has_led_output(), s.boot_protocol);
    post_attach(MsgType::kUsbAttached, index);
    if (g_led_task != nullptr && s.descriptor.has_led_output()) {
        xTaskNotifyGive(g_led_task);
    }
}

void usb_lib_task(void* arg) {
    auto* starter = static_cast<TaskHandle_t>(arg);
    usb_host_config_t config = {};
    config.skip_phy_setup = false;
    config.intr_flags = ESP_INTR_FLAG_LEVEL1;
    const esp_err_t err = usb_host_install(&config);
    xTaskNotify(starter, err == ESP_OK ? 1 : 2, eSetValueWithOverwrite);
    if (err != ESP_OK) {
        vTaskDelete(nullptr);
        return;
    }
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

bool send_led_report(Source& s, hid_host_device_handle_t handle, uint8_t leds) {
    uint8_t payload[9] = {};
    const uint8_t report_id = s.descriptor.led_report_id();
    const size_t size = s.descriptor.build_led_output(leds, payload + 1, sizeof(payload) - 1);
    if (size == 0) {
        return false;
    }
    // HID spec: with report IDs the data stage starts with the ID. Some
    // devices only accept the bare payload, so fall back to that.
    if (s.descriptor.uses_report_ids()) {
        payload[0] = report_id;
        if (hid_class_request_set_report(handle, HID_REPORT_TYPE_OUTPUT, report_id, payload, size + 1) == ESP_OK) {
            return true;
        }
    }
    return hid_class_request_set_report(handle, HID_REPORT_TYPE_OUTPUT, report_id, payload + 1, size) == ESP_OK;
}

void run_bind_job() {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const BindJob job = g_bind_job;
    g_bind_job.pending = false;
    std::memset(g_bind_job.request.key, 0, sizeof(g_bind_job.request.key));
    Source& s = g_sources[job.source];
    const bool usable = job.pending && s.used && !s.closing && s.receiver_config;
    hid_host_device_handle_t handle = s.handle;
    if (usable) {
        s.led_busy = true;  // same handshake as LED writes: no close while in use
    }
    xSemaphoreGive(g_lock);
    if (!job.pending) {
        return;
    }
    dongle::Identity identity;
    bool identity_ok = false;
    bool bound = false;
    if (usable) {
        uint8_t report[1 + dongle::kBindReportSize] = {dongle::kBindReportId};
        dongle::encode_bind(job.request, report + 1, dongle::kBindReportSize);
        if (hid_class_request_set_report(handle, HID_REPORT_TYPE_FEATURE, dongle::kBindReportId, report,
                                         sizeof(report)) == ESP_OK) {
            // The receiver stores the key on its own task; poll until it says so.
            for (int attempt = 0; attempt < 10 && !bound; ++attempt) {
                vTaskDelay(pdMS_TO_TICKS(30));
                identity_ok = read_identity(handle, &identity);
                bound = identity_ok && identity.bound && identity.slot == job.request.slot &&
                        std::memcmp(identity.router_mac, job.request.router_mac, 6) == 0;
            }
        }
        std::memset(report, 0, sizeof(report));  // do not leave the key on the stack
        xSemaphoreTake(g_lock, portMAX_DELAY);
        s.led_busy = false;
        xSemaphoreGive(g_lock);
    }
    post_receiver(MsgType::kReceiverBindResult, job.source, identity_ok, identity, bound, job.request.slot);
}

void run_setups() {
    for (int i = 0; i < kMaxSources; ++i) {
        xSemaphoreTake(g_lock, portMAX_DELAY);
        Source& s = g_sources[i];
        const bool wanted = s.used && !s.closing && s.setup_pending;
        if (wanted) {
            s.setup_pending = false;
            s.led_busy = true;
        }
        xSemaphoreGive(g_lock);
        if (!wanted) {
            continue;
        }
        setup_source(i);
        xSemaphoreTake(g_lock, portMAX_DELAY);
        s.led_busy = false;
        xSemaphoreGive(g_lock);
    }
}

void led_task(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        run_setups();
        run_bind_job();
        const uint8_t leds = g_leds.load();
        for (int i = 0; i < kMaxSources; ++i) {
            xSemaphoreTake(g_lock, portMAX_DELAY);
            Source& s = g_sources[i];
            const int64_t now = esp_timer_get_time();
            const bool wanted = s.used && !s.closing && s.descriptor.has_led_output() && s.led_sent != leds &&
                                s.led_consecutive_failures < kLedMaxFailures && now >= s.led_retry_after_us;
            hid_host_device_handle_t handle = s.handle;
            if (wanted) {
                s.led_busy = true;
            }
            xSemaphoreGive(g_lock);
            if (!wanted) {
                continue;
            }
            const bool ok = send_led_report(s, handle, leds);
            xSemaphoreTake(g_lock, portMAX_DELAY);
            s.led_busy = false;
            if (ok) {
                s.led_sent = leds;
                s.led_consecutive_failures = 0;
                ++s.led_writes;
            } else {
                ++s.led_failures;
                ++s.led_consecutive_failures;
                s.led_retry_after_us = esp_timer_get_time() + kLedBackoffUs;
            }
            xSemaphoreGive(g_lock);
            if (!ok) {
                ESP_LOGW(kTag, "LED output to source %d failed (%u in a row)", i, s.led_consecutive_failures);
            }
        }
    }
}

}  // namespace

esp_err_t init() {
    g_lock = xSemaphoreCreateMutex();
    if (g_lock == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(&usb_lib_task, "usb_lib", 4096, xTaskGetCurrentTaskHandle(), 20, nullptr, 1) !=
        pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    uint32_t result = 0;
    if (xTaskNotifyWait(0, UINT32_MAX, &result, pdMS_TO_TICKS(2000)) != pdTRUE || result != 1) {
        return ESP_FAIL;
    }

    hid_host_driver_config_t hid_config = {};
    hid_config.create_background_task = true;
    hid_config.task_priority = 15;
    hid_config.stack_size = 6144;
    hid_config.core_id = 1;
    hid_config.callback = &driver_event;
    hid_config.callback_arg = nullptr;
    esp_err_t err = hid_host_install(&hid_config);
    if (err != ESP_OK) {
        return err;
    }
    if (xTaskCreatePinnedToCore(&led_task, "usb_worker", 6144, nullptr, 4, &g_led_task, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void set_leds(uint8_t boot_leds) {
    g_leds.store(boot_leds);
    if (g_led_task != nullptr) {
        xTaskNotifyGive(g_led_task);
    }
}

size_t list(InterfaceInfo* out, size_t capacity) {
    size_t count = 0;
    xSemaphoreTake(g_lock, portMAX_DELAY);
    for (int i = 0; i < kMaxSources && count < capacity; ++i) {
        const Source& s = g_sources[i];
        if (!s.used) {
            continue;
        }
        InterfaceInfo& info = out[count++];
        info.source = static_cast<uint8_t>(i);
        info.device_address = s.device_address;
        info.interface = s.interface;
        info.vid = s.vid;
        info.pid = s.pid;
        info.keyboard = s.descriptor.has_keyboard();
        info.mouse = s.descriptor.has_mouse();
        info.consumer = s.descriptor.has_consumer();
        info.led_output = s.descriptor.has_led_output();
        info.boot_protocol = s.boot_protocol;
        info.receiver = s.receiver;
        info.reports = s.reports;
        info.undecoded = s.undecoded;
        info.transfer_errors = s.transfer_errors;
        info.led_writes = s.led_writes;
        info.led_failures = s.led_failures;
    }
    xSemaphoreGive(g_lock);
    return count;
}

esp_err_t bind_receiver(uint8_t source, const dongle::BindRequest& request) {
    if (source >= kMaxSources || g_led_task == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const bool ok = g_sources[source].used && g_sources[source].receiver_config && !g_bind_job.pending;
    if (ok) {
        g_bind_job.pending = true;
        g_bind_job.source = source;
        g_bind_job.request = request;
    }
    xSemaphoreGive(g_lock);
    if (!ok) {
        return ESP_ERR_INVALID_STATE;
    }
    xTaskNotifyGive(g_led_task);
    return ESP_OK;
}

bool hub_support() {
#ifdef CONFIG_USB_HOST_HUBS_SUPPORTED
    return true;
#else
    return false;
#endif
}

}  // namespace router::usb
