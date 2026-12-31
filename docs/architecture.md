# Architecture

```
 USB keyboard ─┐                    ┌──────────── router task (core 1) ────────────┐
 USB mouse ────┤ hub                │                                               │
               └─► usb_input ──────►│ InputPipeline ──► ReportScheduler ──► ble_hid │──► BLE host
   (HID host task: decode with      │   merge, hotkeys,        order, coalesce,     │
    per-interface descriptor;       │   masks, passkey         60 Hz mouse drain,   │
    usb worker: set-up, LEDs,       │                          token bucket         │
    receiver binding)               │                                               │
 IO0 button ─► indicator ──────────►│                                               │
 console (UART 921600) ────────────►│ LinkController: the only place that decides   │
 console (BLE serial service) ─────►│ when to release, terminate, cool down, switch  │
 NimBLE host task ─► ble_hid ──────►│ identity and advertise                         │
   (GAP/GATT events, store cbs)     │                                               │
                                    └───────────────────────────────────────────────┘
                  slot_store (NVS) ◄── NimBLE store callbacks read/write the ACTIVE slot only
                                       │
                         ReceiverHub ──┴─► ESP-NOW (AES-CCM) ─► receiver ─► USB ─► computer
                         (slots bound to a USB receiver instead of a BLE host)
```

Receiver slots are described in [receivers.md](receivers.md).

As of **v0.0.2** the policy is Rust: the boxes for `InputPipeline`,
`ReportScheduler` and `LinkController` are `hidrouter-core`, driven by the
`hidrouter-router` loop. The driver edges (`usb_input`, `ble_hid`,
`slot_store`, `indicator`, `console` and `ReceiverHub`) are the proven C/C++
modules, reused through `hidrouter_router_hal`. The receiver is a Rust app over
`hidrouter_hal` (TinyUSB, ESP-NOW/AES-CCM, `led_strip`).

## Ownership

- **Router app** is Rust (`rust/firmware/router`). Its loop owns every runtime
  decision: link actions, input policy, report scheduling, receiver selection
  and the console commands. The C driver modules post a `RouterMsg`;
  `hidrouter_router_hal` translates it into `hal_router_event_t` on a queue
  the Rust loop drains. Console replies go back the way the command came.
- **USB**: the C `usb_input` driver's callbacks only record and decode. Opening
  an interface, reading its descriptor, SET_PROTOCOL/SET_IDLE, LED reports and
  receiver provisioning run on the usb worker task, because control transfers
  complete on the driver's own task (lessons-learned 10).
- **Rust core** (`rust/crates/hidrouter-core`) is `no_std` + `alloc` and has no
  ESP-IDF headers: descriptor parser, input pipeline, report scheduler, link
  controller, the BLE report map, the receiver link (framing, replay rules,
  `DongleSender`, `ReceiverCore`) and `KeyWatch`, which reports stuck and doubled
  keys without naming them. `cargo test` runs the 125 host cases.
  The C++ `router_core` under `firmware/router/components` is the reference
  implementation. On the router, the USB-host descriptor parser, the BLE
  report encoding and the `ReceiverHub` link policy still run the C++
  reference code; the Rust versions are exercised by the host tests. Two parts
  of the hub exist only in C++: `RateControl` (radio rate to the active
  receiver) and `StallRecorder` (slow deliveries, for `stalls`). The
  receiver uses the Rust `ReceiverCore` for its link policy.
- **C drivers reused through shims**: `dongle_radio` (ESP-NOW, AES-CCM via
  PSA, epoch counter), `json_writer`, `slot_store`, `ble_hid`, `usb_input`,
  `indicator`, `console` and `receivers` (`ReceiverHub`). The shims expose
  them as C functions plus the event queue.
- **slot_store** owns identities, bonds, receiver bindings and labels (one
  record per slot, which `swap` exchanges), plus each slot number's colour. It
  is NimBLE's store backend (installed again after every host sync, lessons-
  learned 12), so the stack reads keys, and restores CCCDs, from the active
  slot's record only. A slot is "paired" exactly when its record holds a
  complete bond. There is no separate flag that could disagree with it.

- **Cores**: Bluetooth, Wi-Fi and the Rust `app_main` task run on core 0. The
  router loop is a FreeRTOS task on core 1, priority 10, so the radio stacks
  cannot hold up input.

## Link controller phases

```
stack_down ─sync─► idle ─(slot paired or pairing)─► advertising ─connect─► connected
                    ▲                                    │                      │ drop reason
                    │                              stale │                      ▼
                    └──── cooldown ◄── disconnecting ◄── releasing ◄────────────┘
                         (250 ms)    (watchdog 3 s)    (60 ms drain)
```

Identity changes (address, name, active bond record) happen only in `idle`.
Drop reasons are `slot_changed`, `slot_cleared`, `pairing_requested`,
`pairing_expired`, `pairing_failed`, `not_encrypted` and `encryption_failed`.

## Latency budget

| Stage | Bound |
|---|---|
| USB report → router queue | HID host task, no blocking calls on this path |
| Router queue → scheduler | same loop iteration |
| Scheduler → controller | token bucket per connection interval; motion waiting 16 ms jumps the queue |
| Controller → host | connection interval (15 ms requested) |
| USB report → receiver's acknowledgement (receiver slots) | 97 % under 15 ms, measured over 3 h 48 min of games |

The router reports ingress→notify latency histograms per report kind
(`stats`), so router-induced lag can be measured separately from radio lag. For
receiver slots, `stalls` measures from USB to acknowledgement.

## Timing constants

| Constant | Value | Where |
|---|---|---|
| Release drain before terminate | 60 ms | `LinkTiming::release_ms` |
| Disconnect watchdog | 3 s | `LinkTiming::disconnect_watchdog_ms` |
| Cooldown before identity change | 250 ms (config) | `LinkTiming::cooldown_ms` |
| Button/Scroll Lock settle | 500 ms (config) | `LinkTiming::settle_ms` |
| Hotkey double-tap window (release to next press) | 300 ms | `InputPipeline::DOUBLE_TAP_MS` |
| Hotkey hold | 1 s | `InputPipeline::HOLD_MS` |
| Hotkey bypass | 30 s | `InputPipeline::BYPASS_MS` |
| LED dims to 25 % after no change | 30 s | `indicator.cpp`, receiver `status_led.cpp` |
| Pairing window | 120 s | `LinkTiming::pairing_window_ms` |
| Kick unencrypted link on a paired slot | 10 s | `LinkTiming::unencrypted_kick_ms` |
| Fast advertising | 30 s at 20–30 ms, then 150–200 ms | `LinkTiming::fast_advertising_ms` |
| Connection parameters | 15 ms / 0 / 4 s, fallback 15–30 ms | `ble_hid.cpp` |
| Long press | 1.5 s | `indicator.cpp` |
| Other receivers left alone after input on the active slot | 2 s | `receivers.cpp` |
| Receiver counts as offline | 3 s unheard | `SenderTiming::offline_after_ms` |
| Frame written off without a radio result | 250 ms | `SenderTiming::ack_timeout_ms` |
| Delivery recorded as a stall | 30 ms | `StallRecorder::kThresholdUs` |
| Radio rate steps up below / down at | 80 °C / 85 °C | `RateControl` |
