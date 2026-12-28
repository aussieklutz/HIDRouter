#pragma once

#include "esp_err.h"

// Serial console on the CH343 UART.
//
// Wire protocol (see docs/serial-protocol.md):
// - Host -> device: one command per line, "[id] command args...".
// - Device -> host: lines starting with '@' are JSON (responses and events);
//   everything else is human-readable log output.
//
// Output goes through the UART driver's TX ring buffer, so writers only block
// when that buffer is full; ESP_LOG output is routed through the same path so
// lines never interleave.
namespace router::console {

esp_err_t init();

// Writes one complete line (a newline is appended). Thread-safe.
void write_line(const char* line);

}  // namespace router::console
