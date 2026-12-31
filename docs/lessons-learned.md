# Lessons From The Exploration Pass

The `main` branch (v0.2 and the "NG" rewrite on top of it) is treated as an
exploration pass. This file records what it taught us, with the concrete
symptom that exposed each lesson and the design response in this rebuild.

The Rust port shipped in **v0.0.2** is recorded in section 14.


## 1. State had too many owners

**Symptom.** After a pairing run the router reported `connected=true` while the
slot said `paired=false`, and the UI still read "pairing". A rerun of the same
journey failed where the previous run passed.

**Cause.** The BLE adapter, the runtime pump, the esp_hidd event loop and the
NimBLE host task all mutated the same flags (`connected_`, `advertising_`,
`pairing_mode_`, a lock-free event ring written from several tasks). `paired`
was a separate flag from the bond material it was meant to describe.

**Response.**
- One router task owns all state. Every other context (NimBLE host task, USB
  host task, button ISR/timer, console) only posts messages to its queue.
- `paired` is derived, never stored: a slot is paired exactly when its slot
  store record holds a complete bond.
- The link controller is pure logic (no ESP-IDF headers) and is unit tested on
  the host.

## 2. Slot bonds were bolted onto a global bond store

**Symptom.** Slot switching needed `ble_store_clear()` + re-import of
`our_sec`/`peer_sec`/`rpa_rec` + a hand restore of the local IRK, ordered
around advertising. CCCD (subscription) records were never captured per slot.

**Cause.** NimBLE's `ble_store_config` is one global table; the product needs
one table per slot identity.

**Response.** The router installs its own NimBLE store callbacks
(`ble_hs_cfg.store_read_cb` / `store_write_cb` / `store_delete_cb`). The store
answers only from the active slot's record. Switching slots is "point the
store at another record" – nothing is exported, imported or cleared. CCCDs are
part of the slot record, so bonded hosts get their notifications back on
reconnect without re-subscribing.

## 3. Clearing a slot left the host holding a stale bond

**Symptom.** "Odd repair" journeys were fragile; re-pairing a cleared slot with
the same host failed or needed the host to forget the device first.

**Cause.** Slot identity addresses were derived deterministically from the
base MAC, so a cleared slot came back with the *same* address. The host still
had keys for that address, tried to encrypt with them, and failed (key missing
/ DHKey check failure).

**Response.** Each slot's identity address is a random static address stored in
the slot record. Clearing a slot rotates it. The host sees a brand new device;
the old entry on the host is an orphan the user can delete at leisure.

## 4. Lag came from the pipeline, not the radio

**Symptom.** Keyboard and mouse both felt much laggier than v0.2, and keys stuck.

**Causes found.**
- Empty keyboard release reports were filtered out (stuck keys).
- Per-report `ESP_LOGI` over a 115200 baud UART. One log line is roughly 7 ms
  of blocking TX time. At mouse report rates that backs up the whole pipeline.
- Keyboard LED output (`SET_REPORT` control transfer) ran on the input path and
  could block until a control-transfer timeout (seen in the log as
  `Control transfer timeout` right before a BLE disconnect).
- Every USB mouse report became one BLE notification. When the link could not
  keep up, the reports queued instead of merging.
- No connection-parameter request, so the host's default interval was used.

**Response.**
- No logging per report. Report history goes into RAM rings that tools query.
  Console runs at 921600 baud.
- Keyboard state changes are queued in order (never dropped, never filtered
  for being empty). Mouse motion is accumulated, and button transitions start
  a new frame. Accumulated motion is never held back: it drains whenever the
  link has room, and any frame that has waited 16 ms jumps the queue, so moving
  motion reaches the host at 60 Hz or better. This only applies while motion is
  pending; an idle mouse sends nothing. A per-connection-interval token
  bucket bounds what is handed to the controller, so latency is bounded instead
  of growing. The budget is sized to always cover 60 Hz mouse plus keyboard.
- USB `SET_REPORT` runs in its own worker task, latest-value-wins, with a short
  timeout and per-device back-off.
- After encryption the router requests a 15 ms interval (Apple-compatible),
  with a fallback.
- The router measures and exposes its own ingress→notify latency.

## 5. USB hub support silently regressed

**Symptom.** Router saw `vid=0x1a40 pid=0x0801 class=0x09` (the hub) and
`External Hubs support disabled`; zero HID interfaces.

**Cause.** `CONFIG_USB_HOST_HUBS_SUPPORTED=y` (needs
`CONFIG_IDF_EXPERIMENTAL_FEATURES=y`) was dropped from `sdkconfig.defaults` in
the NG scaffold, and a stale board-specific `sdkconfig.*` kept it off.

**Response.** Hub support is in `sdkconfig.defaults`. `sdkconfig.*` generated
files are git-ignored. The router reports `usb.hub_support` in `state` and the
hardware suite asserts it.

## 6. Several keyboards, several interfaces

**Symptom.** With hub → keyboard + mouse the router counted 2 keyboards, 1 mouse
and 1 unknown interface. LED output went to whichever keyboard interface was
opened last.

**Response.** USB interfaces are tracked as independent sources. Keyboard state
is the merged union of all keyboard sources. Detaching a source releases
whatever it was holding. LED output goes to every interface whose descriptor
declares an LED output report, using that interface's report ID.

## 7. Tooling drifted from firmware

**Symptom.** `unknown action: query_keyboard_reports` from a manager process
started before the code changed. "Port busy" when the manager held COM10
during flashing. Ports re-enumerated (COM10 disappeared). The validator
treated a pairing success as proof that USB keyboard input worked, which it
did not prove.

**Response.**
- No long-lived manager daemons. Each tool opens the port, does its work and
  closes it. The device keeps a sequence-numbered event ring, so a new session
  can catch up on what happened while no tool was attached.
- Devices identify themselves (`hello` → role, firmware version, build id).
  Tools find boards by asking, not by COM number.
- Opening a port never pulses DTR/RTS, so attaching a tool does not reset the
  board.
- A test asserts the evidence it needs directly (USB ingress counters, BLE
  notify counters, host receipt) instead of inferring one from another.

## 8. Descriptor edits broke HID start-up

**Symptom.** Adding a consumer-control collection made `esp_hidd_dev_init()`
fail. The keyboard logical maximum was `0x65`, which silently drops F13–F24,
international and LANG keys.

**Response.** The router owns its HID-over-GATT service directly on NimBLE. The
report map is a single constant, and a host unit test parses it with the same
descriptor parser the USB side uses, then asserts report IDs, sizes and
logical ranges against the GATT table constants.

## 9. Control keys leaked or stuck across switches

**Response.**
- When the active slot changes, the old host gets an all-released report
  before the link is dropped.
- Keys and buttons physically held at the moment of the switch are masked on
  the new host until they are released. This stops the `2` from
  `Scroll Lock + 2` and any held modifier from leaking or sticking.
- Control usages (Scroll Lock, Pause, Keyboard Power, System Power/Sleep/Wake)
  are removed by an explicit policy stage.

## 10. USB setup deadlocked in the driver callback (rebuild)

**Symptom.** On the first run with real devices, every keyboard and mouse
attached as "keyboard false, mouse false", 5 s apart. A receiver's identity
read timed out, and the late completion then crashed the router
(`spinlock_acquire` assert in `ctrl_xfer_done`).

**Cause.** `usb_host_hid` delivers `HID_HOST_DRIVER_EVENT_CONNECTED` on its
own event task, and control transfers complete on that same task. The router
fetched the report descriptor (lazily, by `hid_host_get_report_descriptor`),
SET_PROTOCOL, SET_IDLE and the receiver identity inside the callback, so each
waited out its 5 s timeout. Injected input bypasses USB, so no test saw it.

**Response.** The callback only records the interface. The USB worker task
opens it, reads the descriptor, sets protocol and idle, starts it, and talks to
receivers. A disconnect waits for the worker (`led_busy`) before closing.
Hardware runs now include real devices on the router's hub.

## 11. Absolute state lost quick taps on the receiver link (rebuild)

**Symptom.** `inject text hello` reached the computer as `h`.

**Cause.** The router sent the latest held state with one frame in flight. A
press and release that both happened while a frame was outstanding collapsed
into "released". A radio retry (up to 250 ms backoff) would do the same to
real typing.

**Response.** Both ends queue held-state transitions (`HeldQueue`): the router
sends each until acknowledged, the receiver hands each to USB in order. Motion
stays an accumulated delta. A hardware test types a sentence as one burst.

## 12. NimBLE replaced the slot store at start-up (rebuild)

**Symptom.** Pairing looked successful, then failed in a loop ("not_bonded"),
later "slot already holds a bond". No bond ever reached a slot, and none
survived a reboot.

**Cause.** With `CONFIG_BT_NIMBLE_STATIC_TO_DYNAMIC=y`, host start-up (the
privacy IRK setup in `ble_hs_pvcy_set_default_irk`) calls
`ble_store_config_init()`, which overwrites `ble_hs_cfg.store_*_cb` with
NimBLE's RAM store. The router installed its per-slot store before that, so
every key went to the shared RAM store (one bond, lost on reboot); only the
status callback stayed ours. Two router races made it worse: NimBLE reports
pairing complete before it writes the keys, and writes them before it reports
encryption.

**Response.** The slot store is installed again in `on_sync`, after every host
start. Pairing success waits for `bond_stored`; a stored bond counts as an
encrypted link; half a bond (one side's keys) is never served and is discarded
at boot. Store writes and deletes are logged.

## 13. A dozing receiver stayed half asleep (rebuild)

**Symptom.** With receiver power saving on, the active receiver was choppy:
mouse motion stuttered and letters doubled. The router lost about 40 % of its
frames to an awake, selected receiver at good signal strength, and the
receiver's 150 ms failsafe kept releasing held keys, so the next refresh typed
them again.

**Cause.** Waking called `esp_wifi_set_ps(WIFI_PS_NONE)` only. The ESP-NOW
wake window (10 ms) and connectionless wake interval (100 ms) set for dozing
stay in force, so after its first doze the radio kept sleeping 90 % of the
time. Separately, the router's fast retries towards dozing receivers queued
ahead of the active receiver's frames.

**Response.** Waking restores the window to its maximum and the interval to
`ESP_WIFI_CONNECTIONLESS_INTERVAL_DEFAULT_MODE`. The active receiver never
dozes while in use (5 idle minutes first). The router heartbeats dozing,
unselected receivers every 4 s, retries 9 ms apart, and holds those
heartbeats back while the active receiver is busy. Measured: 0.2 % loss on
the active receiver, against 41 % before.

## 14. The Rust port kept the drivers and replaced the policy (0.0.2)

**Symptom.** The firmware had to move to Rust without regressing a
hardware-tested Bluetooth, USB-host, USB-device and ESP-NOW stack.

**Approach.** `hidrouter-core` is a byte-for-byte port of the C++ policy
(framing, replay, input pipeline, report scheduler, link controller, HID
descriptors), and runs the same 118 host tests. The receiver and router
applications are Rust. The proven TinyUSB, USB host HID, NimBLE HID, slot
store, ESP-NOW/AES-CCM, NVS, LED and console code stays in C/C++ behind small
shims (`hidrouter_hal`, `hidrouter_router_hal`); the shims translate the
`RouterMsg` stream for the Rust loop. On the router the C++ reference still
supplies the USB descriptor parser, BLE report encoding and the `ReceiverHub`;
the Rust versions are exercised by the host tests.

**Bring-up notes.**
- The wire format is unchanged, so mixed C/Rust endpoints interoperate. A Rust
  receiver ran against the C router before the Rust router replaced it, and a
  C receiver stayed online across the router swap.
- Flashing with the same partition-table offsets preserved NVS: all bonds,
  labels, colours and receiver bindings survived both router and receiver
  flashes.
- Windows: `esp-idf-sys` rejects long build-output paths, so the firmware
  crates use short target directories (`C:\t`, `C:\tr`). `esp-idf-sys` 0.39
  also checks a `libc` `flock` symbol that libc 0.2.190+ no longer declares for
  `espidf`; `rust/firmware/receiver/vendor/esp-idf-sys` drops that one check.
- The C `bootloader` console command sets an RTC force-download flag that
  survives a reset, so a receiver flashed after `bootloader` needs a power
  cycle before it runs the new image.

## 15. An unanswered frame blocks the radio for 50 ms

**Symptom.** On a receiver slot the mouse hitched about once a second, then
caught up in one jump. One other receiver was unplugged.

**Cause.** The router kept calling the unplugged receiver: 4415 frames in
21.6 minutes, none answered, 1126 of them still unfinished after 50 ms. That is
0.87 a second, and the active receiver's frames waited behind each one.

**Fix.** While the active slot is in use, neither offline nor dozing receivers
are called. (One try per 8 s for dozing ones still showed: 40-60 ms every 8 s,
in the `stalls` log.) A receiver announces itself every second, so
nothing is lost by waiting to hear it.

**Found on the way.**

- A receiver unplugged while dozing kept its last status, "dozing", so the
  router retried it every 9 ms for good. A last status is only worth something
  while the peer is still being heard.
- The Rust router ran its loop on the app_main task: priority 1, on core 0 with
  Bluetooth and Wi-Fi. The C firmware used priority 10 on core 1. It now starts
  a plain FreeRTOS task there, which avoids the `std::thread::spawn` assert.
- The radio reports results in order but not for which frame. After a frame was
  written off (50 ms), its late result was taken for the next frame's, and every
  later one was off by one: frames piled up in the driver and motion could be
  sent twice. Results are now counted per peer (`late_results`), and a frame is
  written off only after 250 ms.
- Code runs from flash through a small cache. Encrypting a frame takes 0.14 ms
  back to back (`bench`) but 1.7-1.9 ms in use, mostly reloading code. Timing a
  routine in a tight loop says little about its cost in the running router.
- A held-back heartbeat left its deadline at "now", so the loop spun without
  sleeping. Harmless at priority 1, not at 10.

**Result.** Deliveries of 30 ms or more fell from 0.43 % to 0.035 %, over 3 h 48 min
of games. That includes the faster radio rate added at the same time.

**Tool.** `stalls` on the router console records each slow delivery and what
was going on, so the next hitch does not have to be guessed at.
