# HID Router

**One USB keyboard and mouse, up to six computers.** The HID Router is an
ESP32-S3 that your keyboard and mouse plug into. It presents them to up to six
computers, phones and tablets (*slots*), and switches between them with one
key. Each slot reaches its computer either over **Bluetooth LE**, like any
wireless keyboard, or through a **USB receiver**: a thumb-sized ESP32-S3 that
appears as an ordinary wired keyboard and mouse, so it even works in the BIOS.

![Overview: keyboard and mouse into the router; the router serves Bluetooth hosts and USB receivers](docs/images/overview.svg)

> **The firmware is Rust since v0.0.2.** The router and receiver firmware lives in
> [`rust/`](rust/) and is built with Cargo + `espflash`. The C/C++ tree under
> `firmware/` supplies its hardware drivers, and is kept as the reference
> implementation and for the optional test harness.

- **Six independent slots.** Every slot is its own Bluetooth device
  (`HIDRTR_BLUE_3` and so on) with its own address and bond, so hosts never
  confuse them and a computer can even be paired to two slots.
- **Clean switching.** Held keys are released on the old computer before
  anything reaches the new one, and keys still held during a switch are
  ignored until you let go.
- **Receivers for computers without Bluetooth**, or for when you need a
  wired keyboard: boot menus, BIOS, BitLocker PIN. The radio link is
  encrypted per receiver, and a receiver releases everything by itself if the
  router goes quiet.
- **A slot manager** to label, colour, reorder, pair and clear slots, over
  USB or over Bluetooth.

---

## Contents

- [Hardware](#hardware)
- [Quick start](#quick-start)
- [Everyday use](#everyday-use)
- [The slot manager](#the-slot-manager)
- [How it works](#how-it-works)
- [Building](#building)
- [CI and releases](#ci-and-releases)
- [Troubleshooting](#troubleshooting)
- [Documentation](#documentation)
- [License](#license)

---

## Hardware

| Part | Used as | Notes |
|---|---|---|
| **Freenove ESP32-S3-WROOM** (N8R8: 8 MB flash, 8 MB PSRAM) | the router | Two USB-C ports: one to a computer for power and the console, one for the keyboard and mouse |
| **Waveshare ESP32-S3-Zero** (ESP32-S3FH4R2) | receivers, optional, up to six | One per computer that should get a wired keyboard and mouse |
| USB hub | optional | To connect a separate keyboard and mouse to the router; a powered hub is safest |
| A second ESP32-S3 board | optional | Only for the automated Bluetooth tests (C reference harness, `firmware/harness`) |

### The router: Freenove ESP32-S3-WROOM

![Freenove ESP32-S3-WROOM, labelled: UART and OTG USB-C ports, BOOT and RESET buttons, RGB LED, antenna](docs/images/board-router.svg)

- **UART USB-C** (the CH343 serial chip): to a computer or a USB charger.
  It powers the router and carries its console (a COM port), which the
  slot manager and the developer tools use.
- **OTG USB-C** (the ESP32-S3's own USB): your keyboard, mouse or hub. A
  2.4 GHz mouse or keyboard dongle works too.
- **BOOT** doubles as the slot button. Its LED shows the active slot's
  colour.

### Receivers: Waveshare ESP32-S3-Zero

![Waveshare ESP32-S3-Zero, labelled: USB-C, BOOT and RESET buttons, RGB LED, ceramic antenna](docs/images/board-receiver.svg)

A receiver plugs into the computer and shows up as a USB keyboard, mouse and
media keys, plus a serial console. It has a USB-C socket, so use a short
cable or a C-to-A adapter. A front USB port, or a short extension, gives a
better signal than the back of a metal tower.

*The board pictures are labelled illustrations, not to scale; check the
silkscreen on your board for the port names.*

---

## Quick start

### 1. Get the firmware

Download the latest **[release](../../releases/latest)**:
`hidrouter-router-X.Y.Z.bin`, `hidrouter-receiver-X.Y.Z.bin` and the slot
manager for your system. The current Rust release is **v0.0.3**. To build it
yourself instead, see [Building](#building).

### 2. Flash the router

Connect the router's **UART** USB-C port to your computer, then:

```bash
pip install esptool
esptool --chip esp32s3 write-flash 0x0 hidrouter-router-X.Y.Z.bin
```

The board resets into flashing mode by itself. If you'd rather not install
anything, Espressif's browser flasher, [esptool-js](https://espressif.github.io/esptool-js/),
works in Chrome or Edge: connect, then add the file at `0x0`.

### 3. Connect your keyboard and mouse

Plug them, or a hub with both, into the **OTG** port. The LED shows slot 1's
colour (red).

### 4. Pair a Bluetooth host

1. Pick a slot: hold **Scroll Lock** and press **1**–**6**.
2. Hold the router's **BOOT** button for 1.5 s, until the LED turns white.
   The slot is now discoverable for two minutes.
3. On the computer, phone or tablet, add a Bluetooth device and choose
   `HIDRTR_<COLOUR>_<N>` (for example `HIDRTR_GREEN_2`).
4. When it shows a 6-digit code, type the code on the **router's** keyboard
   and press **Enter**.

The slot remembers the host. Switching back to it later reconnects in about a
second.

### 5. Add a receiver (optional)

1. Flash it: plug the S3-Zero into your computer, hold **BOOT**, tap
   **RESET**, release BOOT, then

   ```bash
   esptool --chip esp32s3 write-flash 0x0 hidrouter-receiver-X.Y.Z.bin
   ```

   Unplug it and plug it back in to start the new firmware.
2. Bind it: select an **empty** slot on the router, then plug the receiver
   into the router's OTG port (or its hub) for a moment. It flashes three
   times and takes on that slot's colour. The encryption key is exchanged over
   the cable, never over the air.
3. Plug the receiver into the computer it should serve. Done.

### Updating

Use the `-app.bin` images, written at `0x10000`. The full images above erase the
pairings, labels and receiver bindings.

```bash
esptool --chip esp32s3 write-flash 0x10000 hidrouter-router-X.Y.Z-app.bin
esptool --chip esp32s3 write-flash 0x10000 hidrouter-receiver-X.Y.Z-app.bin
```

- The slot manager holds the router's port, even with its page closed. Click
  **Release port for 3 min** in it, or quit it: **Quit** on its tray icon, or
  Ctrl+C in its terminal.
- A receiver goes into flashing mode with BOOT and RESET as above, or with
  `bootloader` on its console. Unplug it and plug it back in afterwards.
- Coming from 0.0.2, only the router needs updating: the radio protocol did not
  change in 0.0.3. When in doubt, update the receivers too.
- To update the slot manager, quit it and replace the file. Its settings and logs
  are kept elsewhere.

---

## Everyday use

### Hotkeys

On the keyboard plugged into the router. The defaults:

| Keys | Does |
|---|---|
| **Scroll Lock + 1–6** | Go straight to that slot |
| **Scroll Lock tap** | Back to the previous slot. After `Scroll Lock + 4` on slot 1, tap to return to 1, and tap again to return to 4. The router waits about 0.3 s to make sure it isn't a double tap |
| **Scroll Lock double tap** | Next slot in order |
| **Scroll Lock hold (1 s)** | Hotkeys off for 30 s: Scroll Lock, Pause and digits go to the computer, for when a program needs them |
| **Pause** | Same as Scroll Lock. Many keyboards send Pause's press and release together, so use Scroll Lock for holds and digit combinations |

Tap, double tap and hold can each be set to *previous slot*, *next slot*,
*hotkeys off for 30 s*, *pair or clear the current slot*, or *nothing*. Pause
can be turned off as a hotkey, and so can Scroll Lock + digit. Change them in
the slot manager or with `config hotkey_tap …`
([serial protocol](docs/serial-protocol.md)).

**Always:** Scroll Lock and Pause never reach a computer (outside the 30 s
bypass), and the keyboard's Power and Sleep keys are blocked.

### Router button (BOOT)

| Press | Does |
|---|---|
| Short | Next slot |
| Hold 1.5 s (LED turns white) on an **empty** slot | Pair a Bluetooth host |
| Hold 1.5 s on an **occupied** slot | Clear it: the Bluetooth bond is removed and the slot gets a new address (remove the old entry on that host too); a receiver is unbound |

### While pairing

Type the 6-digit code shown on the host on the router's keyboard, then
**Enter**. **Backspace** corrects a digit; **Esc** cancels. Without a USB
keyboard, pairing falls back to Just Works.

### LEDs

| Router LED (in the active slot's colour) | Means |
|---|---|
| Steady | Connected: the host, or the slot's receiver, is there |
| Flashes the slot number (1–6 flashes), pauses, repeats | Waiting for the slot's host to connect |
| Dim flashes of the slot number every 2 s | The slot is empty |
| Quick flashes | Switching slots |
| Fast blink | Pairing: the slot is discoverable |
| Alternating with white | Type the code from the host |
| White | BOOT held long enough to pair or clear: let go |
| Red rapid blink | Something failed (the slot manager or `events` says what) |

| Receiver LED | Means |
|---|---|
| Bright, slot colour | Selected: your typing goes to this computer |
| Dim, slot colour | Bound, another slot is active (its radio dozes to save power) |
| Short blink each second | Can't hear the router |
| White blink every 2 s | Not bound to a slot |
| Three quick flashes | Just bound |

Both LEDs drop to a quarter of their brightness 30 s after their last change.

### Receivers and power

A receiver lets its radio doze (waking for 10 ms every 100 ms) when its slot
isn't selected, its computer is asleep, its router is quiet, or nobody has
used it for 5 minutes. While it's the active slot and in use, it never dozes,
so there's no extra latency, and the router leaves dozing and unplugged
receivers alone so they can't hold up your input. Selecting its slot, or the first key after 5
idle minutes, wakes it within about a tenth of a second. It runs at 80 MHz and
transmits at 12 dBm by default. Its radio power (low 9, default 12, high
15 dBm) is set per receiver on the router, in the slot manager or with
`receiver power N low|default|high`, and each receiver's temperature shows
there too. The router talks faster to the active receiver (up to 24 Mbit/s) as
long as its chip is cool enough; around 80 °C is normal in long use.

---

## The slot manager

![The slot manager: six slot cards with colours, status and actions; names and addresses are covered](docs/images/ui-light.png)

`hidrouter-ui` is a small program that opens a page in your browser:

- **Label** each slot ("Desk PC", "Work laptop"). Labels stay on the router.
- **Reorder** slots by dragging one card onto another. The host or receiver
  moves with the slot, so nothing needs re-pairing, and the active slot stays
  active under its new number. Colours stay with the slot numbers, and
  receivers change their LED to match straight away.
- **Pick a colour** for each slot from eight; each colour belongs to one
  slot. The Bluetooth name follows the colour (`HIDRTR_PURPLE_2`).
- **Use**, **Pair host** and **Clear** each slot, with a countdown while
  pairing.
- **Configure the hotkeys.**

It follows the system's light or dark theme:

![The slot manager in the dark theme](docs/images/ui-dark.png)

**How it connects.** Over USB if the router's UART port is plugged into this
computer; that way every slot can be managed. Otherwise over Bluetooth,
through the slot this computer is paired with. Only that slot's bonded host
can use the Bluetooth channel. Switching to another slot ends the
Bluetooth connection, so the page asks before doing that.

**Diagnostics.** It can keep a small log of the router's health, for problems
that only show up now and then. It never records what you type
([details](tools/hidrouter-ui/README.md#diagnostics-log)).

**Running it.** Download `hidrouter-ui` from the [releases](../../releases/latest)
and run it.

- **On Windows, double-click it** and it goes to the tray (new in 0.0.4; 0.0.3
  opens the page and keeps a console window). Double-click its icon to open the
  page; right-click for **Open**, **Console** (what it has been doing) and
  **Quit**. Tick **Start with Windows** in the page to have it there from login.
- **From a terminal**, on any system, it opens the page and runs until Ctrl+C.

The tray icon shows the active slot's colour, and is grey when the router isn't
connected:

![The tray icon in each of the eight slot colours, and in grey](docs/images/tray.png)

Running it again while it's running just opens the page; only one copy ever talks
to the router. `hidrouter-ui -demo` shows a simulated router, which needs no
hardware. It listens on `127.0.0.1` only, and each run has its own access token.
[More about it](tools/hidrouter-ui/README.md).

---

## How it works

```
USB keyboard ─┐                ┌── Bluetooth LE HID ──► phone, tablet, laptop (slots paired over BLE)
USB mouse ────┤ hub ─► router ─┤
              ┘                └── ESP-NOW (AES-CCM) ─► receiver ─► USB ─► computer (receiver slots)
```

- **Slots are identities.** Each slot has its own static random Bluetooth
  address, name and bond, stored in its own record. The Bluetooth stack only
  ever sees the active slot's record, so switching slots is switching
  records ([edge cases](docs/ble-pairing-edge-cases.md)).
- **One input pipeline** merges every keyboard and mouse, applies the
  hotkeys, and masks keys held across a switch. A report scheduler then sends
  to the active host in order, with mouse motion coalesced, never dropped.
- **Receivers** get a random 128-bit key over the USB cable when bound. Every
  radio frame is sealed with AES-128-CCM, numbered so replays are rejected,
  and echoes the other side's boot number, so recordings from before a reboot
  are refused. Keys and buttons are sent as state and queued until
  acknowledged; a receiver releases everything after 150 ms without the
  router ([receivers](docs/receivers.md)).
- **The policy is Rust where it matters.** `hidrouter-core` (framing, replay,
  link policy, report scheduling and the input pipeline) runs on the PC under
  `cargo test` and in the firmware. The Rust router/receiver applications drive
  it; the proven USB host, TinyUSB, NimBLE, ESP-NOW, NVS and LED stacks remain
  C/C++ behind small shims, and the router's HID descriptor parsing and
  per-receiver link hub are still the C++ reference code
  ([architecture](docs/architecture.md)).

---

## Building

The shipping firmware is Rust. The C/C++ tree under `firmware/` is the
reference implementation and the optional Bluetooth test harness.

### Rust firmware

Prerequisites: Rust (rustup), the Xtensa toolchain, `espflash` and `ldproxy`.

```bash
cargo install espup
espup install
cargo install espflash ldproxy
. $HOME/export-esp.sh          # export-esp.ps1 on Windows
```

`esp-idf-sys` downloads ESP-IDF 6.0.3 and its GCC toolchain on the first build.

```bash
cd rust
cargo test                       # 125 core tests, no hardware

cd firmware/router
cargo build --release            # router ELF
cd ../receiver
cargo build --release            # receiver ELF
```

On Windows, set `CARGO_TARGET_DIR` to a short path (for example `C:\t` or
`C:\tr`) before building: ESP-IDF's native builder rejects long build paths.
On other systems the default `target/` directory is fine, and CI uses
`CARGO_TARGET_DIR=target`.

Flash, preserving the existing NVS (bonds, labels, receiver bindings):

```bash
espflash flash --partition-table rust/firmware/router/partitions.csv <router-elf>
espflash flash --partition-table rust/firmware/receiver/partitions.csv <receiver-elf>
```

The partition table must be passed explicitly: the build's own table is
ESP-IDF's 1 MiB default. `--partition-table` keeps the NVS layout, so bonds,
labels and receiver bindings survive. A merged image written at `0x0`
overwrites NVS; update an existing board with the `*-app.bin` image at
`0x10000` instead.

For a blank board, build single images:

```bash
espflash save-image --merge --chip esp32s3 --flash-size 8mb \
  --partition-table rust/firmware/router/partitions.csv <router-elf> \
  hidrouter-router-X.Y.Z.bin
espflash save-image --merge --chip esp32s3 --flash-size 4mb \
  --partition-table rust/firmware/receiver/partitions.csv <receiver-elf> \
  hidrouter-receiver-X.Y.Z.bin
```

### C/C++ reference

The reference tree still builds with PlatformIO/ESP-IDF 6 (the dev container
has that toolchain):

```bash
bash tests/host/run.sh                 # router_core unit tests
pio run -d firmware/router             # C router   -> .pio/build/router/
pio run -d firmware/receiver           # C receiver -> .pio/build/receiver/
pio run -d firmware/harness            # optional test harness
```

### Developer tools

`hidrouter` finds boards by asking them (`hello`), not by COM number:

```bash
hidrouter ports                       # which board is on which port
hidrouter router state                # any console command
hidrouter bind 3                      # bind a receiver plugged into this PC
hidrouter watch                       # live events
python -m pytest tests/hw -v          # hardware journeys
```

Its `flash` commands still drive the C reference build; for the Rust firmware
use the `cargo` + `espflash` commands above. Every run keeps raw logs in
`artifacts/runs/`. The console protocol is in
[docs/serial-protocol.md](docs/serial-protocol.md).

### Layout

| Path | What |
|---|---|
| `rust/crates/hidrouter-core/` | Rust core: protocol, link policy, scheduling, HID, slots |
| `rust/firmware/router/` | Rust router firmware (Rust app + C driver shims) |
| `rust/firmware/receiver/` | Rust receiver firmware (Rust app + C driver shims) |
| `firmware/` | C/C++ reference firmware and the optional Bluetooth test harness |
| `firmware/router/components/router_core/` | C++ reference core, unit tested on the PC |
| `tools/hidrouter/` | Python developer tools and CLI |
| `tools/hidrouter-ui/` | The slot manager (Go, local web UI, Windows tray icon) |
| `tests/host/`, `tests/hw/` | C core unit tests; hardware journeys |
| `docs/` | Design notes |

---

## CI and releases

- **Rust firmware**: build from `rust/firmware/router` and
  `rust/firmware/receiver` with `cargo build --release`, then package with
  `espflash save-image` (see [Building](#building)). `v0.0.2` is the first
  Rust release.
- **C/C++ reference**: the original PlatformIO projects under `firmware/`
  still build, and the optional Bluetooth test harness is built from there.
- **CI** ([ci.yml](.github/workflows/ci.yml)) runs the Rust core's `cargo
  test`, builds the Rust router and receiver, tests and builds the C reference
  firmware and the Go slot manager, and checks the Python tools. It runs on
  Linux.
- **Releases** ([release.yml](.github/workflows/release.yml)): in the
  **Actions** tab, run **Release** with a version such as `0.0.4`. It builds
  and stamps the Rust router/receiver, packages a merged image to write at
  `0x0` plus an app-only image with `espflash save-image`, builds the optional
  C harness and the slot manager, adds SHA-256 checksums, and publishes release
  `v0.0.4` with generated notes.

The router and receivers share one radio protocol, so the simple rule is to flash
them all from the same release.

---

## Troubleshooting

| Symptom | Try |
|---|---|
| The host can't pair, or pairs and drops | Remove the old `HIDRTR_…` entry on the host, then pair again. Clearing a slot gives it a new address, so old entries never come back to life |
| Keyboard or mouse ignored | `hidrouter router usb` lists what the router sees. Use the **OTG** port; with several devices, a powered hub |
| Receiver blinks once a second | It can't hear the router: is the router on, and is the receiver bound to this router? Move it to a front port or an extension |
| Receiver blinks white | Not bound: plug it into the router while an empty slot is selected |
| A program needs Scroll Lock or Pause | Hold Scroll Lock for 1 s: hotkeys are off for 30 s |
| `hidrouter` can't find a board | The slot manager holds the router's port, even with its page closed: click **Release port for 3 min** in it, or quit it from its tray icon. Or pass `--port` |
| Double-clicking the slot manager seems to do nothing | It is in the tray, perhaps behind the **^** arrow: drag the icon out to keep it in view. Double-click the icon to open the page |
| The tray icon is grey | No router: check the UART cable, or Bluetooth. Open the page to see why it can't connect |
| The mouse hitches, or a key sticks or doubles, now and then | Tick **Keep a log** in the slot manager and click **Something just went wrong** when it happens ([details](tools/hidrouter-ui/README.md#diagnostics-log)) |

---

## Documentation

- [docs/receivers.md](docs/receivers.md): receivers, binding, the radio protocol, failsafes
- [docs/serial-protocol.md](docs/serial-protocol.md): every console command and event, over USB and Bluetooth
- [docs/architecture.md](docs/architecture.md): tasks, ownership, latency, timing constants
- [docs/ble-pairing-edge-cases.md](docs/ble-pairing-edge-cases.md): Bluetooth identity, pairing and switching cases handled
- [docs/lessons-learned.md](docs/lessons-learned.md): what earlier versions got wrong, and why the design is as it is
- [tools/hidrouter-ui/README.md](tools/hidrouter-ui/README.md): the slot manager, its tray icon, options and diagnostics log
- [rust/README.md](rust/README.md): the Rust firmware, build and status
- [rust/PORTING.md](rust/PORTING.md): what moved to Rust and what stayed in C

## License

Copyright 2026 aussieklutz. Licensed under the
[Apache License, Version 2.0](LICENSE); see [NOTICE](NOTICE) for third-party
components.
