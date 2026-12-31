# USB Receivers

A slot can be served by a **receiver** instead of Bluetooth: a small ESP32-S3
board plugged into the target computer's USB port. The router sends it input
over ESP-NOW and the receiver presents an ordinary wired USB keyboard and
mouse. Phones and tablets keep using BLE slots; any slot can be either.

| | BLE slot | Receiver slot |
|---|---|---|
| What the computer sees | Bluetooth HID device | wired USB keyboard + mouse |
| BIOS/UEFI, boot menus, BitLocker PIN | no | yes (boot keyboard) |
| Switching to it | release, disconnect, cooldown, advertise, host reconnects (~1 s) | release old, select new (milliseconds) |
| Input latency added by the link | one or more connection intervals (15 ms requested) | one ESP-NOW frame (2-4 ms on the radio; 97 % of input is acknowledged within 15 ms of reaching the router) |
| Pairing edge cases (bond loss, RPAs, Service Changed, ...) | all of [ble-pairing-edge-cases.md](ble-pairing-edge-cases.md) | none: the OS never pairs anything |
| Lock LEDs from the computer | yes | yes |
| Wake a sleeping computer | depends on the host | yes, by a key or button press (USB remote wakeup) |

## Hardware

Receivers must be able to act as a USB device. Among Espressif chips only the
S2, S3 and P4 can; the C3/C5/C6/H2 have a fixed USB serial/JTAG port and
cannot be a keyboard. The S2 has no Bluetooth, which is fine for a receiver,
but the firmware targets the S3.

The reference board is the **Waveshare ESP32-S3-Zero** (ESP32-S3FH4R2):
USB-C wired to the native USB pins, WS2812 on GPIO21, BOOT on GPIO0, UART0 on
the GPIO43/44 edge pads. The C reference's PlatformIO board file is
`firmware/boards/waveshare_esp32_s3_zero.json`.

- It has a USB-C socket, not a plug: use a short cable or a C-to-A adapter.
- The antenna is ceramic. Rear ports on a metal tower case attenuate a lot;
  prefer a front port or a short extension.
- Some batches wire the LED as RGB, others GRB: `config led_order rgb|grb`.

## Firmware

The shipping receiver firmware is Rust: `rust/firmware/receiver`, built on
`hidrouter-core` with the proven TinyUSB, ESP-NOW/AES-CCM and `led_strip`
drivers behind `hidrouter_hal`. It keeps the same USB device (VID/PID, report
IDs, CDC console) and the same radio protocol as the C reference
(`firmware/receiver`), so a Rust receiver talks to a C router and vice versa.

```bash
cd rust/firmware/receiver
cargo build --release
espflash flash --partition-table rust/firmware/receiver/partitions.csv <receiver-elf>
```

The router and receivers share one radio protocol, so the simple rule is to flash
them all from the same release. The protocol did not change between 0.0.2 and
0.0.3, so 0.0.2 receivers work with a 0.0.3 router.

## What the computer sees

One composite device, VID `0x303A`, PID `0x8352`:

| Interface | Class | Purpose |
|---|---|---|
| 0 | HID boot keyboard | 8-byte reports, lock-LED output. Works before the OS loads. |
| 1 | HID mouse + consumer + vendor | Report ID 1: 5 buttons, 16-bit X/Y, wheel, pan. Boot mouse (3 bytes) when the host selects boot protocol. Report ID 2: consumer usage. Report IDs 3-5: provisioning feature reports (identity, bind, unbind) in a vendor collection (usage page `0xFF48`). |
| 2-3 | CDC ACM | The JSON console, same line protocol as the router |

The ESP32-S3's USB controller has only four IN endpoints besides EP0, all
taken by keyboard, mouse and CDC, so provisioning cannot have an interface
of its own. Its interface number is part of the contract
(`dongle::kConfigInterface`).

## Binding (pairing a receiver)

Plug the receiver into the router's USB port (directly or through the hub)
while the slot you want is selected and empty.

1. The router recognises the VID/PID, ignores the receiver's keyboard and
   mouse interfaces (they would echo the router's own output back as input),
   and reads the identity feature report from interface 1.
2. It generates a random 128-bit key and writes it with the bind feature
   report: router MAC, channel, slot, key, router epoch.
3. It reads the identity back until the receiver confirms, then stores the
   binding in the slot record (format 2) and starts sending to it.

The key only ever travels over the cable. Each receiver gets its own key, so
a receiver taken from one computer cannot forge input to another.

Refusals are explicit (`receiver_attached` event, red flash): an occupied
slot is never overwritten. Select an empty slot, or clear this one, and plug
the receiver in again. A receiver already bound to another slot moves to the
selected one; its old slot is cleared.

Bench binding without moving the receiver: `hidrouter bind N`. It asks the
router for a binding (`receiver issue N MAC`) and hands the blob to the
receiver's console (`bind HEX`). The blob contains the key, so this path is
for a trusted PC.

Unbinding: clear the slot on the router (IO0 long press or `clear N`), which
also sends the receiver an authenticated unbind; or hold the receiver's BOOT
button for 3 s; or `unbind` on its console. Pairing a BLE host to a receiver
slot clears the slot first, exactly like re-pairing a BLE slot.

## Link protocol

ESP-NOW on channel 1, unicast, no ESP-NOW-level encryption. Every frame is
sealed with AES-128-CCM (16-byte tag) using the receiver's key:

```
'H' 'R' version direction | epoch u32 | counter u32 | ciphertext | tag
\________________ authenticated (AAD) ______________/
nonce = direction | epoch | counter | 0 0 0 0
```

- **Nonce uniqueness:** the epoch is a boot counter persisted in NVS before
  first use; the counter restarts at 1 each boot. Direction is in the nonce,
  so both sides can share the key.
- **Replay:** each side accepts strictly increasing (epoch, counter) per peer.
  The window only moves after the tag verifies, so forged frames cannot push
  it forward. Duplicates (a lost MAC ACK makes the radio retransmit) are
  dropped the same way.
- **Freshness across reboots:** a receiver is power-cycled whenever its
  computer reboots, which empties its replay window. So every message echoes
  the peer's current epoch, and content is only acted on when the echo
  matches. Recorded frames from before the reboot carry the old echo and are
  ignored. The first frames after a boot only teach the epoch; the
  handshake completes within one status exchange.

Messages:

| Message | Direction | Content |
|---|---|---|
| state | router → receiver | selected flag, full keyboard state (modifiers + 6 keys), buttons, consumer usage, motion delta (16-bit X/Y, wheel, pan), echo, slot number and colour |
| unbind | router → receiver | forget the key |
| status | receiver → router | host lock LEDs, USB mounted/suspended/remote-wakeup, dozing, hold-release count, firmware version, echo |

## Delivery and failsafes

Router side (`dongle::DongleSender`, one per receiver):

- One frame in flight per receiver. Motion arriving meanwhile is folded into
  the next frame; held-state changes (keys, buttons, consumer) are queued and
  each is sent until acknowledged, so a tap that starts and ends while a frame
  is outstanding still reaches the computer. The receiver queues them the same
  way on the USB side.
- Keyboard, buttons and consumer are absolute state: a lost frame is healed
  by the next. While anything is held, the state is refreshed every 20 ms;
  otherwise a heartbeat goes out every second.
- Motion is a delta. If the radio reports a frame lost (no MAC ACK), its
  motion goes back into the accumulator and is resent with the next frame.
  After 8 consecutive losses, stale motion is dropped rather than delivered
  as one late lurch.
- Idle mouse, no frames: motion frames exist only while motion is pending.
- Only the active slot's receiver is "selected". All others are sent
  everything released, so a receiver can never hold a key for a slot that
  is not active.

Receiver side (`dongle::ReceiverCore`):

- **Hold timeout:** if anything is held and no valid state frame arrives for
  150 ms, the receiver releases everything on its own and counts it
  (`hold_releases`). With the computer on a wired port, the receiver is the
  only place that can guarantee a release when the router goes quiet.
- USB reports are sent only on change; a busy endpoint is retried on the
  next 1 ms frame without losing anything.
- Remote wakeup only on a new key or button press, never on mouse motion,
  so a bumped desk does not wake the computer.
- Status goes out on change (at least 10 ms apart) and every second.

## Switching

Selecting a receiver slot needs no radio handshake: the router marks that
receiver selected and the previous one deselected (released) in the same
loop iteration. Keys held during the switch are masked on the new slot until
released, as for BLE. Switching from a BLE slot to a receiver slot still
releases and disconnects the BLE host (the controller's normal path), but
input flows to the receiver immediately.

## Router integration

- `LinkController` knows which slots have receivers: they never advertise,
  count as occupied (long press clears them), and clearing or re-pairing
  unbinds the receiver.
- Wi-Fi starts only when a slot has a receiver (or one is being bound), so
  BLE-only setups do not pay for coexistence. With both running, BLE and
  ESP-NOW share the radio through the coexistence scheduler; measure with
  `receivers` (`ack_mean_us`, `lost`) and BLE `stats`.
- `receivers` on the router console lists each receiver: online, RSSI, USB
  state, host LEDs, temperature, transmit power, radio rate, frames, losses, authentication failures, replays, stale
  echoes, radio delivery time, and router input→radio latency.
- `stalls` finds hitches: how long input for the active receiver took from USB
  to the radio's acknowledgement, as a histogram, and for each delivery over
  30 ms (the last 24) what was going on. A large `loop_us` means the router was
  late, `radio_us` that a single frame took long, `lost` that frames were
  resent, and `other_slots` which receivers shared the radio. The totals
  (`loop_us`, `seal_us`, `send_us`, `radio_us`) time each step. `mouse_gaps`
  counts pauses between the mouse's own reports. Bluetooth slots are not
  covered; see `stats`.

## Power and LED

- **Doze.** When the receiver is not needed quickly (its slot is not selected,
  its computer is asleep or absent, the router is quiet, it is unbound, or it
  is selected but has had no input for 5 minutes), its radio sleeps and wakes
  for 10 ms every 100 ms (ESP-NOW connectionless modem sleep). While it is the
  active slot and in use it never dozes: dozing there made typing choppy.
  It never dozes with keys, buttons or motion still to hand to USB. Its
  status says it is dozing; the router then retries every 9 ms instead of
  backing off (heartbeats to an unselected dozing receiver go every 4 s, not
  every second), and does not drop motion, so a selection or the first key
  after an idle spell lands within about one interval and wakes it.
- **Router side:** a frame nobody answers can keep the router's radio busy for
  60 ms, and a dozing receiver answers only in its wake window. So while the
  active slot (receiver or Bluetooth) is in use, and for 2 s after, dozing
  receivers get no heartbeats. Real content (input, releases, selection or
  identity changes) never waits. A dozing receiver allows the router 10 s of
  silence (3 s when awake), so its LED may blink "router lost" meanwhile; that
  is harmless and ends with the next heartbeat or selection.
- **Offline receivers:** one not heard from for 3 s is offline, even if its
  last status said it was dozing. It is not called at all while the active slot
  is in use, and otherwise once every 5 s. It sends a status every second once
  it is powered again, and the router answers that at once.
- **Radio rate:** frames to the active receiver start at 1 Mbit/s and step up
  to 6, 12 and 24. A step up needs its chip below 80 °C, and is kept only if
  frames got quicker without getting lost; one that failed is tried again after
  a minute, then after twice as long each time. At 85 °C it steps back down.
  Everyone else is always called at 1 Mbit/s, which reaches furthest. `rate`
  on the console fixes the rate, to compare.
- **80 MHz CPU**, plenty for ESP-NOW and USB HID.
- **Transmit power, set on the router**: low 9, default 12 or high 15 dBm per
  receiver (`receiver power N low|default|high`, or the slot manager). It is
  stored with the receiver's binding, so it moves with the receiver on a swap,
  and every state frame carries it. Receivers report their chip temperature
  and the power in use in every status (`receivers` on the router).
- **LED** in the slot's colour: bright when selected, dim otherwise; a quarter
  of that 30 s after the last change.
- `state` → `power`: mode (`config power eco|full`), whether it dozes, the
  share of time dozed, and chip temperature.

## Slot number and colour

Every state frame carries the receiver's slot number and colour, so after a
`swap` or a `color` change the receiver shows its new colour at once and
remembers both for its next boot.

## Flashing

The receiver's only USB port is its keyboard, so flashing goes through ROM
download mode.

**Rust firmware:**

1. Put the receiver into download mode: send `bootloader` on its console (it
   hands the USB pins back to the USB-Serial-JTAG controller and reboots into
   the ROM), or hold **BOOT** and tap **RESET**.
2. Write the image:

   ```bash
   espflash flash --partition-table rust/firmware/receiver/partitions.csv <receiver-elf>
   ```

   The ELF is under your Cargo target directory (`target/...` on other
   systems, or the short `CARGO_TARGET_DIR` you set on Windows).

3. If you used the `bootloader` command, **unplug and replug** the receiver:
   that command sets an RTC force-download flag which survives a reset. (The
   BOOT+RESET route does not.)

**C reference:** `hidrouter flash receiver` sends `bootloader`, waits for the
download port, builds and uploads `firmware/receiver` with PlatformIO, and
restarts it with a watchdog reset. A board that has never run this firmware:
hold BOOT, tap RESET, then `hidrouter flash receiver --port COMx`.

## Not handled (yet)

- Channel changes: fixed at channel 1. Changing it means re-binding every
  receiver.
- Several routers: one receiver is bound to one router.
- Absolute pointers; more than 6 simultaneous keys (6-key rollover, as on
  the BLE path).

## Validation

Three receivers on Windows 11 PCs. `tests/hw/test_receivers.py` passes: bind,
typing, a 43-character burst in order, motion sums, release on switch and on
router silence, unbind, receiver reboot, latency (about 2 ms radio delivery,
no losses at short range). Binding by plugging into the router's port works;
a real keyboard and mouse on the router's hub drive the receiver's computer;
dozing, and following a swap or colour change, work on the boards.

The Rust receiver (v0.0.2) was verified on the same boards: first against the
existing C router, then against the Rust router, with Rust and C receivers
online at the same time and NVS bonds preserved across the flashes.

Version 0.0.3 ran 3 h 48 min of games on one receiver slot: 764,719 deliveries,
no input frames lost, 97.4 % under 15 ms and 0.035 % at 30 ms or more (worst
153 ms). The radio reached 24 Mbit/s within two minutes and stayed there. The
receiver's chip settled at 79-81 °C.

Not yet validated on hardware: the BLE↔receiver switching journey with the
harness, coexistence under heavy BLE load, and waking a dozing receiver by
selecting its slot (covered by unit tests).
