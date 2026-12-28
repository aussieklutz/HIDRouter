#include "console.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "router.hpp"

namespace router::console {

namespace {

constexpr uart_port_t kPort = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
constexpr int kRxBuffer = 1024;
constexpr int kTxBuffer = 16384;
constexpr size_t kMaxLine = 190;

SemaphoreHandle_t g_write_lock = nullptr;

void write_raw(const char* data, size_t length) {
    if (g_write_lock == nullptr) {
        fwrite(data, 1, length, stdout);
        return;
    }
    xSemaphoreTake(g_write_lock, portMAX_DELAY);
    uart_write_bytes(kPort, data, length);
    xSemaphoreGive(g_write_lock);
}

int log_vprintf(const char* fmt, va_list args) {
    char line[256];
    const int n = vsnprintf(line, sizeof(line), fmt, args);
    if (n <= 0) {
        return n;
    }
    size_t length = static_cast<size_t>(n) < sizeof(line) ? static_cast<size_t>(n) : sizeof(line) - 1;
    if (static_cast<size_t>(n) >= sizeof(line)) {
        line[sizeof(line) - 2] = '\n';
    }
    write_raw(line, length);
    return n;
}

void reader_task(void*) {
    char line[kMaxLine + 1];
    size_t length = 0;
    bool overflow = false;
    uint8_t chunk[64];
    for (;;) {
        const int n = uart_read_bytes(kPort, chunk, sizeof(chunk), pdMS_TO_TICKS(50));
        for (int i = 0; i < n; ++i) {
            const char c = static_cast<char>(chunk[i]);
            if (c == '\r' || c == '\n') {
                if (overflow) {
                    write_line("@{\"evt\":\"console_error\",\"error\":\"line too long\"}");
                } else if (length > 0) {
                    line[length] = '\0';
                    post_command(line);
                }
                length = 0;
                overflow = false;
                continue;
            }
            if (length < kMaxLine) {
                line[length++] = c;
            } else {
                overflow = true;
            }
        }
    }
}

}  // namespace

esp_err_t init() {
    g_write_lock = xSemaphoreCreateMutex();
    if (g_write_lock == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    if (!uart_is_driver_installed(kPort)) {
        const esp_err_t err = uart_driver_install(kPort, kRxBuffer, kTxBuffer, 0, nullptr, 0);
        if (err != ESP_OK) {
            return err;
        }
    }
    esp_log_set_vprintf(&log_vprintf);
    if (xTaskCreatePinnedToCore(&reader_task, "console", 4096, nullptr, 3, nullptr, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void write_line(const char* line) {
    const size_t length = std::strlen(line);
    if (g_write_lock == nullptr) {
        fwrite(line, 1, length, stdout);
        fputc('\n', stdout);
        return;
    }
    xSemaphoreTake(g_write_lock, portMAX_DELAY);
    uart_write_bytes(kPort, line, length);
    uart_write_bytes(kPort, "\n", 1);
    xSemaphoreGive(g_write_lock);
}

}  // namespace router::console
