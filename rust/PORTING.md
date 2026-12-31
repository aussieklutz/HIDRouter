# Rust port: status and design

**v0.0.2 is the first Rust release.** The router, the receivers and the portable
core are on hardware; the C/C++ tree under `firmware/` is the reference.

## What moved to Rust

`rust/crates/hidrouter-core` is a byte-for-byte port of the firmware's decision
logic, checked by 125 host tests that follow `tests/host`. `no_std` + `alloc`,
no external crates.

| C/C++ reference | Rust | Notes |
|---|---|---|
| `router_core/hid_types.hpp` | `hid.rs` | `KeyboardState`, `MouseSample`, `DecodedInput`, usage/page/LED constants |
| `router_core/dongle_protocol.{hpp,cpp}` | `dongle/protocol.rs` | header/nonce, state/status/unbind, provisioning reports, `ReplayGuard`, TX levels |
| `router_core/dongle_link.{hpp,cpp}` | `dongle/link.rs` | `HeldQueue`, `DongleSender`, `ReceiverCore`, doze and heartbeat policy |
| `router_core/report_scheduler.{hpp,cpp}` | `report_scheduler.rs` | token bucket, mouse deadline, per-kind ordering, `unpop` |
| `router_core/input_pipeline.{hpp,cpp}` | `input_pipeline.rs` | hotkey gestures, bypass, masking, passkey capture, extra buttons |
| `router_core/link_controller.{hpp,cpp}` | `link_controller.rs` | slot transitions, pairing window, receiver slots, swap |
| `router_core/hid_descriptor.{hpp,cpp}` | `hid_descriptor.rs` | report-descriptor parser, input decoding, LED output |
| `router_core/ble_report_map.{hpp,cpp}` | `ble_report_map.rs` | report map and encoders |
| `router_core/slot_palette.hpp` | `palette.rs` | names and LED levels |
| `common/components/json_writer` | `json.rs` | append-only JSON builder |
| (none) | `key_watch.rs` | stuck and doubled keys, reported without naming them |
| `router_core/stall_recorder.hpp` | (none) | slow deliveries, part of `ReceiverHub` |
| `router_core/rate_control.hpp` | (none) | radio rate to the active receiver, part of `ReceiverHub` |

The applications are Rust too:

- **Receiver** (`rust/firmware/receiver`): binding/NVS, USB output flushing,
  power/doze, LED, events and console commands.
- **Router** (`rust/firmware/router`): the `router.cpp` orchestrator, link
  actions, input policy, receiver selection, indicator view and every console
  command.

Wire compatibility is a hard requirement and is preserved: `STATE_SIZE == 25`,
`STATUS_SIZE == 13`, protocol version 1, the same magic bytes, report IDs and
HID report map.

## What stayed in C/C++

The proven hardware stacks have no maintained Rust bindings, so they are
compiled from `firmware/` behind small C shims:

| Driver | Used by | Shim |
|---|---|---|
| `usb_input.cpp` (USB host HID, hubs, receiver provisioning) | router | `hidrouter_router_hal` |
| `ble_hid.cpp` (NimBLE HID-over-GATT, serial service) | router | `hidrouter_router_hal` |
| `slot_store.cpp` (per-slot bonds, NimBLE store backend) | router | `hidrouter_router_hal` |
| `indicator.cpp`, `console.cpp` (WS2812, UART console) | router | `hidrouter_router_hal` |
| `receivers.cpp` (`ReceiverHub` per-slot senders) | router | `hidrouter_router_hal` |
| `dongle_radio.cpp` (ESP-NOW, AES-CCM via PSA, epoch counter) | both | `hidrouter_router_hal` / `hidrouter_hal` |
| `json_writer.hpp` | both | header-only |
| receiver USB descriptors/CDC and status LED | receiver | reimplemented in `hidrouter_hal.cpp` (the original `usb_device.cpp`/`status_led.cpp` are not compiled) |
| `espressif/usb_host_hid`, `espressif/esp_tinyusb`, `espressif/led_strip` | both | ESP-IDF components |

The receiver shim re-implements the USB descriptors and status LED rather than
compiling `usb_device.cpp`/`status_led.cpp`; keep the descriptor copy in
`hidrouter_hal.cpp` in step with the C reference.

The shims translate the C `RouterMsg` stream into `hal_router_event_t` and
expose the driver namespaces as C functions, so the Rust loop owns policy while
the drivers own their tasks, queues and USB/radio details.

## Verified on hardware (v0.0.2)

- A Rust receiver ran against the **C router** before the router swap, proving
  the wire format.
- The Rust router then ran with a mixed set of receivers: Rust and C receivers
  stayed online, slots switched, and BLE + USB host + ESP-NOW coexisted.
- Flashing with the original partition offsets preserved NVS: all bonds,
  labels, colours and receiver bindings survived both router and receiver
  flashes.

## Verified on hardware (v0.0.3)

- 3 h 48 min of games on a receiver slot: 764,719 deliveries, 97.4 % under 15 ms,
  0.035 % at 30 ms or more, no input frames lost.
- The radio stayed at 24 Mbit/s after the first two minutes, with the receiver's
  chip at up to 81 °C.

## Build

```
cargo install espup
espup install
cargo install espflash ldproxy
. $HOME/export-esp.sh          # export-esp.ps1 on Windows
```

- Target: `xtensa-esp32s3-espidf` (the ESP32-S3 is Xtensa LX7).
- Stack: `esp-idf-sys` + `esp-idf-hal` + `esp-idf-svc`, ESP-IDF **v6.0.3**
  (matching the C project).
- Host tests do not need the Xtensa toolchain: `cd rust && cargo test`.
- Windows: the native builder rejects long build-output paths; set
  `CARGO_TARGET_DIR` to a short path (`C:\t`, `C:\tr`) before building. On
  other systems the default `target/` is fine and CI uses `target`.
- Local builds report `0.0.0-dev`; the release workflow stamps
  `HIDRTR_FW_VERSION`, `HIDRTR_FW_MAJOR` and `HIDRTR_FW_MINOR`.
- `esp-idf-sys` 0.39 checks a `libc` `flock` symbol that libc 0.2.190+ no longer
  declares for `espidf`. `rust/firmware/receiver/vendor/esp-idf-sys` (patched,
  used by both crates) drops that one check.

Build and flash:

```bash
cd rust/firmware/router && cargo build --release
cd ../receiver && cargo build --release

espflash flash --partition-table rust/firmware/router/partitions.csv <router-elf>
espflash flash --partition-table rust/firmware/receiver/partitions.csv <receiver-elf>
```

Single images for a blank board:

```bash
espflash save-image --merge --chip esp32s3 --flash-size 8mb \
  --partition-table rust/firmware/router/partitions.csv <router-elf> \
  hidrouter-router-X.Y.Z.bin
espflash save-image --merge --chip esp32s3 --flash-size 4mb \
  --partition-table rust/firmware/receiver/partitions.csv <receiver-elf> \
  hidrouter-receiver-X.Y.Z.bin
```

## Known limitations / next

- The USB host HID, TinyUSB HID, NimBLE HID and slot-store layers remain C
  shims. They are intentionally reused, not a stopgap in the Rust policy.
- On the router, the C++ reference still runs the HID descriptor parser, BLE
  report encoding and `ReceiverHub`; the Rust versions are host-tested. A change
  to the link policy (`dongle_link`) belongs in both.
- Cargo does not notice changes under `firmware/`: see
  [README.md](README.md#build-the-firmware).
- CI and the release workflow build the Rust firmware with `cargo` +
  `espflash`; the optional C harness still comes from `firmware/harness`.
- The C `bootloader` console command sets an RTC force-download flag that
  survives a reset; a receiver flashed that way needs a power cycle.
