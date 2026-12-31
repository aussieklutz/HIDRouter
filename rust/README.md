# HID Router — Rust port

**Release: v0.0.3.** In development: 0.0.4.

This directory is the Rust conversion of the ESP32-S3 firmware. The C/C++
firmware under `firmware/` remains the reference, and supplies the hardware
drivers this firmware is built on.

## Status

| Layer | State |
|---|---|
| Portable core (protocol, link policy, scheduling, HID decoding, slot policy) | **Ported and tested** — 125 host tests; `tests/host` checks the C++ core the same way. The stall recorder and radio rate control are C++ only, the key watch Rust only |
| Receiver firmware | **Rust app + C driver shim** (TinyUSB HID/CDC, ESP-NOW/AES-CCM, WS2812). Runs on three boards. |
| Router firmware | **Rust orchestrator + C driver shim** (USB host HID, NimBLE HID, slot store, WS2812 indicator, UART console, receiver hub). Runs on hardware with BLE, USB HID and ESP-NOW together; bonds, labels and receiver bindings survive an update. |

The Rust application owns the policy (`hidrouter-core` and the receiver/router
orchestrators). The proven hardware stacks are compiled from `firmware/` behind
small C shims, because ESP-IDF has no Rust bindings for USB host HID, TinyUSB HID or
the NimBLE HID stack.

## Layout

```
rust/
  Cargo.toml                         workspace for the host-tested core
  crates/hidrouter-core/             no_std core (protocol, link, scheduling, HID)
  firmware/receiver/                 Rust receiver app + hidrouter_hal shim
  firmware/router/                   Rust router app + hidrouter_router_hal shim
  firmware/receiver/vendor/          patched esp-idf-sys 0.39.0 (drops a stale
                                     libc `flock` check that no longer compiles
                                     for espidf)
```

## Run the core tests

```
cd rust
cargo test
```

## Build the firmware

Prerequisites: `espup install`, `espflash`, and the ESP-IDF tools that
`esp-idf-sys` downloads automatically.

```
cd rust/firmware/receiver
cargo build          # or: cd rust/firmware/router
```

Both crates select the `esp` toolchain and ESP-IDF v6.0.3. On Windows, set
`CARGO_TARGET_DIR` to a short path (`C:\t`/`C:\tr`) because ESP-IDF's native
builder rejects long build paths; elsewhere the default `target/` is fine.
Cargo does not notice changes to the C/C++ under `firmware/`; after one, run
`cargo clean -p esp-idf-sys --release` first (`--release` as for the build).
Flash with the matching partition table:

```
espflash flash --partition-table rust/firmware/receiver/partitions.csv <elf>
espflash flash --partition-table rust/firmware/router/partitions.csv <elf>
```

The full version is reported in `hello`/`state`; the receiver's status frames
carry only major.minor (the protocol has no patch byte). Local builds report
`0.0.0-dev`; the release workflow stamps `HIDRTR_FW_VERSION`,
`HIDRTR_FW_MAJOR` and `HIDRTR_FW_MINOR`.

## Deliberate differences from the C++

- Fixed-size arrays on the hot path; `alloc` only for the HID descriptor parser.
- Wrap-safe deadline arithmetic (`hidrouter_core::reached`).
- Byte-identical wire format: `STATE_SIZE == 25`, `STATUS_SIZE == 13`, protocol
  version 1, the same report map, so mixed C/Rust endpoints interoperate during
  bring-up.
