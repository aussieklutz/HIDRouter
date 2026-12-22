// HID Router test harness (COM11 role).
//
// A controllable BLE HID host built on Bluedroid + esp_hidh, deliberately a
// different stack from the router's NimBLE so tests exercise real interop.
// It scans, pairs (as a display-only host, so the router must type the
// passkey), reconnects, forgets bonds, switches privacy on and off, writes
// keyboard LED output reports and records every input report it receives.
//
// Wire protocol: same as the router (docs/serial-protocol.md). Lines starting
// with '@' are JSON; everything else is log output.

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gattc_api.h"
#include "esp_hidh.h"
#include "esp_hidh_gattc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define TAG "harness"
#ifdef HIDRTR_FW_VERSION
#define FW_VERSION HIDRTR_FW_VERSION  // release builds
#else
#define FW_VERSION "3.0.0-dev"
#endif
#define CONSOLE_PORT ((uart_port_t)CONFIG_ESP_CONSOLE_UART_NUM)
#define MAX_LINE 190
#define MAX_RESULTS 24
#define REPORT_RING 256
#define MAX_REPORT 16
#define OUT_SIZE 4096

typedef struct {
    uint8_t bda[6];
    uint8_t addr_type;
    int rssi;
    bool connectable;
    bool discoverable;
    char name[32];
} scan_result_t;

typedef struct {
    uint32_t seq;
    uint32_t t_us;
    uint16_t report_id;
    uint8_t usage;
    uint8_t length;
    uint8_t data[MAX_REPORT];
} report_t;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_write_lock;
static SemaphoreHandle_t s_scan_done;
static SemaphoreHandle_t s_open_done;
static QueueHandle_t s_commands;

static scan_result_t s_results[MAX_RESULTS];
static int s_result_count;
static bool s_scanning;

static esp_hidh_dev_t *s_dev;
static uint8_t s_dev_bda[6];
static bool s_open_ok;
static int s_last_close_reason = -1;
static uint32_t s_last_passkey;
static bool s_auth_success;
static int s_auth_fail_reason;
static uint8_t s_pending_bda[6];

static report_t s_reports[REPORT_RING];
static uint32_t s_report_seq = 1;
static bool s_stream;

static bool s_autoconnect;
static uint8_t s_auto_bda[6];
static uint8_t s_auto_type;
static char s_io[12] = "display";
static bool s_privacy;
static uint32_t s_event_seq = 1;

static char s_out[OUT_SIZE];
static size_t s_out_len;

// ---- output --------------------------------------------------------------------

static void write_line(const char *line)
{
    xSemaphoreTake(s_write_lock, portMAX_DELAY);
    uart_write_bytes(CONSOLE_PORT, line, strlen(line));
    uart_write_bytes(CONSOLE_PORT, "\n", 1);
    xSemaphoreGive(s_write_lock);
}

static int log_vprintf(const char *fmt, va_list args)
{
    char line[256];
    int n = vsnprintf(line, sizeof(line), fmt, args);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
        xSemaphoreTake(s_write_lock, portMAX_DELAY);
        uart_write_bytes(CONSOLE_PORT, line, len);
        xSemaphoreGive(s_write_lock);
    }
    return n;
}

// Builds into s_out; only the command task uses these.
static void out_reset(void)
{
    s_out_len = 0;
    s_out[0] = '\0';
}

static void out(const char *fmt, ...)
{
    if (s_out_len + 1 >= OUT_SIZE) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(s_out + s_out_len, OUT_SIZE - s_out_len, fmt, args);
    va_end(args);
    if (n > 0) {
        s_out_len += (size_t)n;
        if (s_out_len >= OUT_SIZE) {
            s_out_len = OUT_SIZE - 1;
        }
    }
}

static void reply_ok(uint32_t id, const char *result)
{
    static char line[OUT_SIZE + 64];
    snprintf(line, sizeof(line), "@{\"id\":%lu,\"ok\":true,\"result\":%s}", (unsigned long)id,
             result ? result : "{}");
    write_line(line);
}

static void reply_error(uint32_t id, const char *error)
{
    char line[256];
    snprintf(line, sizeof(line), "@{\"id\":%lu,\"ok\":false,\"error\":\"%s\"}", (unsigned long)id, error);
    write_line(line);
}

static void emit(const char *name, const char *fmt, ...)
{
    char body[200] = "";
    if (fmt != NULL) {
        va_list args;
        va_start(args, fmt);
        vsnprintf(body, sizeof(body), fmt, args);
        va_end(args);
    }
    char line[300];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t seq = s_event_seq++;
    xSemaphoreGive(s_lock);
    snprintf(line, sizeof(line), "@{\"evt\":\"%s\",\"seq\":%lu,\"t\":%lu%s%s}", name, (unsigned long)seq,
             (unsigned long)(esp_timer_get_time() / 1000), body[0] ? "," : "", body);
    write_line(line);
}

static void addr_str(const uint8_t *bda, char *buf)
{
    // Bluedroid keeps addresses most-significant byte first.
    sprintf(buf, "%02x:%02x:%02x:%02x:%02x:%02x", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

static bool parse_addr(const char *text, uint8_t *bda)
{
    unsigned v[6];
    if (text == NULL || sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        bda[i] = (uint8_t)v[i];
    }
    return true;
}

// ---- GAP -------------------------------------------------------------------------

static void store_result(const struct ble_scan_result_evt_param *r)
{
    uint8_t name_len = 0;
    uint8_t *name = esp_ble_resolve_adv_data_by_type((uint8_t *)r->ble_adv, r->adv_data_len + r->scan_rsp_len,
                                                     ESP_BLE_AD_TYPE_NAME_CMPL, &name_len);
    if (name == NULL) {
        name = esp_ble_resolve_adv_data_by_type((uint8_t *)r->ble_adv, r->adv_data_len + r->scan_rsp_len,
                                                ESP_BLE_AD_TYPE_NAME_SHORT, &name_len);
    }
    uint8_t flags_len = 0;
    uint8_t *flags = esp_ble_resolve_adv_data_by_type((uint8_t *)r->ble_adv, r->adv_data_len,
                                                      ESP_BLE_AD_TYPE_FLAG, &flags_len);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = -1;
    for (int i = 0; i < s_result_count; ++i) {
        if (memcmp(s_results[i].bda, r->bda, 6) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0 && s_result_count < MAX_RESULTS) {
        slot = s_result_count++;
        memset(&s_results[slot], 0, sizeof(s_results[slot]));
    }
    if (slot >= 0) {
        scan_result_t *e = &s_results[slot];
        memcpy(e->bda, r->bda, 6);
        e->addr_type = r->ble_addr_type;
        e->rssi = r->rssi;
        e->connectable = r->ble_evt_type == ESP_BLE_EVT_CONN_ADV || r->ble_evt_type == ESP_BLE_EVT_CONN_DIR_ADV;
        if (flags != NULL && flags_len > 0) {
            e->discoverable = (flags[0] & (ESP_BLE_ADV_FLAG_LIMIT_DISC | ESP_BLE_ADV_FLAG_GEN_DISC)) != 0;
        }
        if (name != NULL && name_len > 0) {
            size_t n = name_len < sizeof(e->name) - 1 ? name_len : sizeof(e->name) - 1;
            memcpy(e->name, name, n);
            e->name[n] = '\0';
        }
    }
    xSemaphoreGive(s_lock);
}

static void gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    char addr[18];
    switch (event) {
    case ESP_GAP_BLE_SCAN_RESULT_EVT:
        if (param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT) {
            store_result(&param->scan_rst);
        } else if (param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_CMPL_EVT) {
            s_scanning = false;
            xSemaphoreGive(s_scan_done);
        }
        break;
    case ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT:
        if (s_scanning) {
            s_scanning = false;
            xSemaphoreGive(s_scan_done);
        }
        break;
    case ESP_GAP_BLE_SEC_REQ_EVT:
        esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
        break;
    case ESP_GAP_BLE_PASSKEY_NOTIF_EVT:
        s_last_passkey = param->ble_security.key_notif.passkey;
        addr_str(param->ble_security.key_notif.bd_addr, addr);
        emit("passkey", "\"passkey\":\"%06lu\",\"peer\":\"%s\"", (unsigned long)s_last_passkey, addr);
        break;
    case ESP_GAP_BLE_PASSKEY_REQ_EVT:
        memcpy(s_pending_bda, param->ble_security.ble_req.bd_addr, 6);
        emit("passkey_request", NULL);
        break;
    case ESP_GAP_BLE_NC_REQ_EVT:
        emit("numeric_comparison", "\"value\":%lu", (unsigned long)param->ble_security.key_notif.passkey);
        esp_ble_confirm_reply(param->ble_security.key_notif.bd_addr, true);
        break;
    case ESP_GAP_BLE_AUTH_CMPL_EVT:
        s_auth_success = param->ble_security.auth_cmpl.success;
        s_auth_fail_reason = param->ble_security.auth_cmpl.fail_reason;
        addr_str(param->ble_security.auth_cmpl.bd_addr, addr);
        emit("auth_complete", "\"success\":%s,\"fail_reason\":%d,\"peer\":\"%s\",\"auth_mode\":%d",
             s_auth_success ? "true" : "false", s_auth_fail_reason, addr, param->ble_security.auth_cmpl.auth_mode);
        break;
    case ESP_GAP_BLE_SET_LOCAL_PRIVACY_COMPLETE_EVT:
        emit("privacy", "\"enabled\":%s,\"status\":%d", s_privacy ? "true" : "false",
             param->local_privacy_cmpl.status);
        break;
    default:
        break;
    }
}

// ---- HID host -----------------------------------------------------------------------

static void hidh_cb(void *handler_args, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_hidh_event_data_t *param = (esp_hidh_event_data_t *)event_data;
    char addr[18];
    switch ((esp_hidh_event_t)id) {
    case ESP_HIDH_OPEN_EVENT:
        if (param->open.status == ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_dev = param->open.dev;
            memcpy(s_dev_bda, esp_hidh_dev_bda_get(s_dev), 6);
            s_open_ok = true;
            xSemaphoreGive(s_lock);
            addr_str(s_dev_bda, addr);
            emit("open", "\"peer\":\"%s\",\"name\":\"%s\"", addr, esp_hidh_dev_name_get(param->open.dev));
        } else {
            s_open_ok = false;
            emit("open_failed", "\"status\":%d", param->open.status);
        }
        xSemaphoreGive(s_open_done);
        break;
    case ESP_HIDH_INPUT_EVENT: {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        report_t *r = &s_reports[s_report_seq % REPORT_RING];
        r->seq = s_report_seq++;
        r->t_us = (uint32_t)esp_timer_get_time();
        r->report_id = param->input.report_id;
        r->usage = (uint8_t)param->input.usage;
        r->length = param->input.length < MAX_REPORT ? (uint8_t)param->input.length : MAX_REPORT;
        memcpy(r->data, param->input.data, r->length);
        report_t copy = *r;
        xSemaphoreGive(s_lock);
        if (s_stream) {
            char hex[MAX_REPORT * 2 + 1] = "";
            for (int i = 0; i < copy.length; ++i) {
                sprintf(hex + i * 2, "%02x", copy.data[i]);
            }
            emit("input", "\"rseq\":%lu,\"t_us\":%lu,\"id\":%u,\"usage\":\"%s\",\"data\":\"%s\"",
                 (unsigned long)copy.seq, (unsigned long)copy.t_us, copy.report_id,
                 esp_hid_usage_str((esp_hid_usage_t)copy.usage), hex);
        }
        break;
    }
    case ESP_HIDH_CLOSE_EVENT:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_last_close_reason = param->close.reason;
        if (s_dev == param->close.dev) {
            s_dev = NULL;
        }
        xSemaphoreGive(s_lock);
        emit("close", "\"reason\":%d", param->close.reason);
        esp_hidh_dev_free(param->close.dev);
        break;
    default:
        break;
    }
}

// ---- operations --------------------------------------------------------------------

static bool scan_for(uint32_t seconds)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_result_count = 0;
    xSemaphoreGive(s_lock);
    xSemaphoreTake(s_scan_done, 0);
    esp_ble_scan_params_t params = {
        .scan_type = BLE_SCAN_TYPE_ACTIVE,
        .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
        .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
        .scan_interval = 0x50,
        .scan_window = 0x30,
        .scan_duplicate = BLE_SCAN_DUPLICATE_DISABLE,
    };
    esp_ble_gap_set_scan_params(&params);
    vTaskDelay(pdMS_TO_TICKS(20));
    s_scanning = true;
    if (esp_ble_gap_start_scanning(seconds) != ESP_OK) {
        s_scanning = false;
        return false;
    }
    return xSemaphoreTake(s_scan_done, pdMS_TO_TICKS(seconds * 1000 + 2000)) == pdTRUE;
}

static bool find_result(const char *name, const uint8_t *bda, scan_result_t *outp)
{
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_result_count; ++i) {
        if ((name != NULL && strcmp(s_results[i].name, name) == 0) ||
            (bda != NULL && memcmp(s_results[i].bda, bda, 6) == 0)) {
            *outp = s_results[i];
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return found;
}

static bool open_device(const uint8_t *bda, uint8_t addr_type, uint32_t timeout_ms)
{
    xSemaphoreTake(s_open_done, 0);
    s_open_ok = false;
    if (esp_hidh_dev_open((uint8_t *)bda, ESP_HID_TRANSPORT_BLE, addr_type) == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_open_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return false;
    }
    return s_open_ok;
}

static void apply_io(const char *mode)
{
    esp_ble_io_cap_t io = ESP_IO_CAP_OUT;
    if (strcmp(mode, "kbddisp") == 0) {
        io = ESP_IO_CAP_KBDISP;
    } else if (strcmp(mode, "none") == 0) {
        io = ESP_IO_CAP_NONE;
    } else if (strcmp(mode, "keyboard") == 0) {
        io = ESP_IO_CAP_IN;
    } else {
        mode = "display";
    }
    snprintf(s_io, sizeof(s_io), "%s", mode);
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io, sizeof(io));
}

static void write_bonds(void)
{
    int count = esp_ble_get_bond_device_num();
    out("\"bonds\":[");
    if (count > 0) {
        esp_ble_bond_dev_t *list = calloc((size_t)count, sizeof(esp_ble_bond_dev_t));
        if (list != NULL && esp_ble_get_bond_device_list(&count, list) == ESP_OK) {
            for (int i = 0; i < count; ++i) {
                char addr[18];
                addr_str(list[i].bd_addr, addr);
                out("%s\"%s\"", i ? "," : "", addr);
            }
        }
        free(list);
    }
    out("]");
}

static int remove_bonds(const uint8_t *only)
{
    int count = esp_ble_get_bond_device_num();
    int removed = 0;
    if (count <= 0) {
        return 0;
    }
    esp_ble_bond_dev_t *list = calloc((size_t)count, sizeof(esp_ble_bond_dev_t));
    if (list != NULL && esp_ble_get_bond_device_list(&count, list) == ESP_OK) {
        for (int i = 0; i < count; ++i) {
            if (only == NULL || memcmp(list[i].bd_addr, only, 6) == 0) {
                if (esp_ble_remove_bond_device(list[i].bd_addr) == ESP_OK) {
                    ++removed;
                }
            }
        }
    }
    free(list);
    return removed;
}

// ---- autoconnect ---------------------------------------------------------------------

// Behaves like a desktop OS: while not connected, keep looking for the
// bonded device and reconnect when it advertises.
static void autoconnect_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));
        if (!s_autoconnect || s_dev != NULL) {
            continue;
        }
        if (!scan_for(1)) {
            continue;
        }
        scan_result_t found;
        if (s_autoconnect && s_dev == NULL && find_result(NULL, s_auto_bda, &found) && found.connectable) {
            emit("autoconnect_attempt", NULL);
            open_device(found.bda, found.addr_type, 15000);
        }
    }
}

// ---- commands ----------------------------------------------------------------------------

static void cmd_state(uint32_t id)
{
    char addr[18] = "";
    out_reset();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool connected = s_dev != NULL;
    if (connected) {
        addr_str(s_dev_bda, addr);
    }
    uint32_t next = s_report_seq;
    xSemaphoreGive(s_lock);
    out("{\"fw\":\"%s\",\"uptime_ms\":%lu,\"connected\":%s,\"peer\":\"%s\",\"io\":\"%s\",\"privacy\":%s,",
        FW_VERSION, (unsigned long)(esp_timer_get_time() / 1000), connected ? "true" : "false", addr, s_io,
        s_privacy ? "true" : "false");
    char auto_addr[18] = "";
    if (s_autoconnect) {
        addr_str(s_auto_bda, auto_addr);
    }
    out("\"autoconnect\":\"%s\",\"last_close_reason\":%d,\"last_passkey\":\"%06lu\",\"auth_success\":%s,"
        "\"auth_fail_reason\":%d,\"next_report\":%lu,\"stream\":%s,",
        auto_addr, s_last_close_reason, (unsigned long)s_last_passkey, s_auth_success ? "true" : "false",
        s_auth_fail_reason, (unsigned long)next, s_stream ? "true" : "false");
    write_bonds();
    out("}");
    reply_ok(id, s_out);
}

static void cmd_scan(uint32_t id, int argc, char **argv)
{
    uint32_t seconds = argc >= 2 ? (uint32_t)strtoul(argv[1], NULL, 10) : 3;
    if (seconds == 0 || seconds > 30) {
        seconds = 3;
    }
    if (!scan_for(seconds)) {
        reply_error(id, "scan failed");
        return;
    }
    out_reset();
    out("{\"results\":[");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_result_count; ++i) {
        char addr[18];
        addr_str(s_results[i].bda, addr);
        out("%s{\"addr\":\"%s\",\"addr_type\":%u,\"rssi\":%d,\"name\":\"%s\",\"connectable\":%s,\"discoverable\":%s}",
            i ? "," : "", addr, s_results[i].addr_type, s_results[i].rssi, s_results[i].name,
            s_results[i].connectable ? "true" : "false", s_results[i].discoverable ? "true" : "false");
    }
    xSemaphoreGive(s_lock);
    out("]}");
    reply_ok(id, s_out);
}

static void cmd_connect(uint32_t id, int argc, char **argv)
{
    if (s_dev != NULL) {
        reply_error(id, "already connected");
        return;
    }
    if (argc < 2) {
        reply_error(id, "connect NAME|AA:BB:CC:DD:EE:FF [timeout_s]");
        return;
    }
    uint8_t bda[6];
    const bool by_addr = parse_addr(argv[1], bda);
    uint32_t timeout_s = argc >= 3 ? (uint32_t)strtoul(argv[2], NULL, 10) : 60;
    scan_result_t target;
    bool found = false;
    for (int attempt = 0; attempt < 3 && !found; ++attempt) {
        scan_for(2);
        found = find_result(by_addr ? NULL : argv[1], by_addr ? bda : NULL, &target);
    }
    if (!found) {
        reply_error(id, "device not found");
        return;
    }
    if (!open_device(target.bda, target.addr_type, timeout_s * 1000)) {
        reply_error(id, "open failed");
        return;
    }
    char addr[18];
    addr_str(target.bda, addr);
    out_reset();
    out("{\"peer\":\"%s\",\"addr_type\":%u,\"name\":\"%s\"}", addr, target.addr_type, target.name);
    reply_ok(id, s_out);
}

static void cmd_reports(uint32_t id, int argc, char **argv)
{
    uint32_t since = argc >= 2 ? (uint32_t)strtoul(argv[1], NULL, 10) : 0;
    out_reset();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t oldest = s_report_seq > REPORT_RING ? s_report_seq - REPORT_RING + 1 : 1;
    if (since < oldest) {
        since = oldest;
    } else if (since > s_report_seq) {
        since = s_report_seq;
    }
    out("{\"oldest\":%lu,\"reports\":[", (unsigned long)oldest);
    uint32_t seq = since;
    bool first = true;
    for (; seq < s_report_seq && s_out_len + 128 < OUT_SIZE; ++seq) {
        const report_t *r = &s_reports[seq % REPORT_RING];
        char hex[MAX_REPORT * 2 + 1] = "";
        for (int i = 0; i < r->length; ++i) {
            sprintf(hex + i * 2, "%02x", r->data[i]);
        }
        out("%s{\"seq\":%lu,\"t_us\":%lu,\"id\":%u,\"usage\":\"%s\",\"data\":\"%s\"}", first ? "" : ",",
            (unsigned long)r->seq, (unsigned long)r->t_us, r->report_id,
            esp_hid_usage_str((esp_hid_usage_t)r->usage), hex);
        first = false;
    }
    xSemaphoreGive(s_lock);
    out("],\"next\":%lu}", (unsigned long)seq);
    reply_ok(id, s_out);
}

static void handle_command(char *line)
{
    char *argv[8] = {0};
    int argc = 0;
    uint32_t id = 0;
    for (char *tok = strtok(line, " \t"); tok != NULL && argc < 8; tok = strtok(NULL, " \t")) {
        if (argc == 0 && id == 0 && isdigit((unsigned char)tok[0])) {
            id = (uint32_t)strtoul(tok, NULL, 10);
            continue;
        }
        argv[argc++] = tok;
    }
    if (argc == 0) {
        return;
    }
    const char *cmd = argv[0];
    if (strcmp(cmd, "hello") == 0) {
        out_reset();
        out("{\"role\":\"harness\",\"fw\":\"%s\",\"build\":\"%s %s\",\"uptime_ms\":%lu,\"protocol\":1}", FW_VERSION,
            __DATE__, __TIME__, (unsigned long)(esp_timer_get_time() / 1000));
        reply_ok(id, s_out);
    } else if (strcmp(cmd, "state") == 0) {
        cmd_state(id);
    } else if (strcmp(cmd, "scan") == 0) {
        cmd_scan(id, argc, argv);
    } else if (strcmp(cmd, "connect") == 0) {
        cmd_connect(id, argc, argv);
    } else if (strcmp(cmd, "disconnect") == 0) {
        esp_hidh_dev_t *dev = s_dev;
        if (dev == NULL) {
            reply_error(id, "not connected");
            return;
        }
        esp_hidh_dev_close(dev);
        reply_ok(id, NULL);
    } else if (strcmp(cmd, "unbond") == 0) {
        uint8_t bda[6];
        int removed = 0;
        if (argc >= 2 && strcmp(argv[1], "all") == 0) {
            removed = remove_bonds(NULL);
        } else if (argc >= 2 && parse_addr(argv[1], bda)) {
            removed = remove_bonds(bda);
        } else {
            reply_error(id, "unbond all|AA:BB:CC:DD:EE:FF");
            return;
        }
        out_reset();
        out("{\"removed\":%d}", removed);
        reply_ok(id, s_out);
    } else if (strcmp(cmd, "io") == 0 && argc >= 2) {
        apply_io(argv[1]);
        reply_ok(id, NULL);
    } else if (strcmp(cmd, "passkey") == 0 && argc >= 2) {
        esp_ble_passkey_reply(s_pending_bda, true, (uint32_t)strtoul(argv[1], NULL, 10));
        reply_ok(id, NULL);
    } else if (strcmp(cmd, "privacy") == 0 && argc >= 2) {
        s_privacy = strcmp(argv[1], "on") == 0;
        esp_ble_gap_config_local_privacy(s_privacy);
        reply_ok(id, NULL);
    } else if (strcmp(cmd, "autoconnect") == 0 && argc >= 2) {
        if (strcmp(argv[1], "off") == 0) {
            s_autoconnect = false;
        } else if (parse_addr(argv[1], s_auto_bda)) {
            s_auto_type = argc >= 3 ? (uint8_t)strtoul(argv[2], NULL, 10) : BLE_ADDR_TYPE_RANDOM;
            s_autoconnect = true;
        } else {
            reply_error(id, "autoconnect off|AA:BB:CC:DD:EE:FF [addr_type]");
            return;
        }
        reply_ok(id, NULL);
    } else if (strcmp(cmd, "reports") == 0) {
        cmd_reports(id, argc, argv);
    } else if (strcmp(cmd, "stream") == 0 && argc >= 2) {
        s_stream = strcmp(argv[1], "on") == 0;
        reply_ok(id, NULL);
    } else if (strcmp(cmd, "led") == 0 && argc >= 2) {
        esp_hidh_dev_t *dev = s_dev;
        if (dev == NULL) {
            reply_error(id, "not connected");
            return;
        }
        uint8_t leds = (uint8_t)strtoul(argv[1], NULL, 0);
        if (esp_hidh_dev_output_set(dev, 0, 1, &leds, 1) != ESP_OK) {
            reply_error(id, "output report failed");
            return;
        }
        reply_ok(id, NULL);
    } else if (strcmp(cmd, "reboot") == 0) {
        reply_ok(id, NULL);
        uart_wait_tx_done(CONSOLE_PORT, pdMS_TO_TICKS(500));
        esp_restart();
    } else if (strcmp(cmd, "help") == 0) {
        reply_ok(id, "\"hello | state | scan [s] | connect NAME|ADDR [timeout_s] | disconnect | unbond all|ADDR | "
                     "io display|kbddisp|none|keyboard | passkey N | privacy on|off | autoconnect ADDR|off | "
                     "reports [since] | stream on|off | led BITS | reboot\"");
    } else {
        reply_error(id, "unknown command; try help");
    }
}

static void command_task(void *arg)
{
    (void)arg;
    char line[MAX_LINE + 1];
    for (;;) {
        if (xQueueReceive(s_commands, line, portMAX_DELAY) == pdTRUE) {
            handle_command(line);
        }
    }
}

static void reader_task(void *arg)
{
    (void)arg;
    char line[MAX_LINE + 1];
    size_t len = 0;
    uint8_t chunk[64];
    for (;;) {
        int n = uart_read_bytes(CONSOLE_PORT, chunk, sizeof(chunk), pdMS_TO_TICKS(50));
        for (int i = 0; i < n; ++i) {
            char c = (char)chunk[i];
            if (c == '\r' || c == '\n') {
                if (len > 0) {
                    line[len] = '\0';
                    xQueueSend(s_commands, line, 0);
                }
                len = 0;
            } else if (len < MAX_LINE) {
                line[len++] = c;
            }
        }
    }
}

// ---- init ------------------------------------------------------------------------------------

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    s_lock = xSemaphoreCreateMutex();
    s_write_lock = xSemaphoreCreateMutex();
    s_scan_done = xSemaphoreCreateBinary();
    s_open_done = xSemaphoreCreateBinary();
    s_commands = xQueueCreate(4, MAX_LINE + 1);
    if (!uart_is_driver_installed(CONSOLE_PORT)) {
        uart_driver_install(CONSOLE_PORT, 1024, 16384, 0, NULL, 0);
    }
    esp_log_set_vprintf(&log_vprintf);
    esp_log_level_set("BT_HCI", ESP_LOG_WARN);

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroid_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(gap_cb));

    // Behave like a desktop host: Secure Connections, MITM, bonding, and a
    // display so the router (KeyboardOnly) has to type the passkey.
    esp_ble_auth_req_t auth = ESP_LE_AUTH_REQ_SC_MITM_BOND;
    uint8_t key_size = 16;
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t rsp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth, sizeof(auth));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(init_key));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(rsp_key));
    apply_io("display");

    ESP_ERROR_CHECK(esp_ble_gattc_register_callback(esp_hidh_gattc_event_handler));
    esp_hidh_config_t config = {
        .callback = hidh_cb,
        .event_stack_size = 4096,
        .callback_arg = NULL,
    };
    ESP_ERROR_CHECK(esp_hidh_init(&config));

    xTaskCreate(reader_task, "reader", 3072, NULL, 5, NULL);
    xTaskCreate(command_task, "commands", 6144, NULL, 4, NULL);
    xTaskCreate(autoconnect_task, "autoconnect", 4096, NULL, 3, NULL);
    emit("boot", "\"fw\":\"%s\"", FW_VERSION);
}
