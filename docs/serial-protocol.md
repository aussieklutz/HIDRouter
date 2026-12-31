# Serial Protocol

The router and harness use the same line protocol on their USB-UART bridge
at **921600 baud, 8N1**. Tools must open the port with DTR and RTS inactive.
Toggling them resets the ESP32-S3. Receivers speak it on their USB CDC port
(baud rate irrelevant) and mirror it on UART0 (GPIO43/44, 921600).

The Rust firmware implements the same command set and reply envelope,
with the events and paging fields shown below. The wire format is identical to
the C reference, so Rust and C endpoints interoperate during bring-up.

The baud rate needs `CONFIG_ESP_CONSOLE_UART_CUSTOM=y`: with the default
console UART, ESP-IDF ignores `CONFIG_ESP_CONSOLE_UART_BAUDRATE` and runs at
115200.

### Over Bluetooth

The router also carries its console over a GATT service laid out like the
Nordic UART Service:

| UUID | Role |
|---|---|
| `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` | service |
| `6E400002-…` | RX: write (with or without response) command bytes |
| `6E400003-…` | TX: notifications carrying reply and event lines |

Writes are accepted only on an encrypted link from the bonded host of the
active slot (anything else gets Insufficient Authentication), so only a
computer that already types into the router can manage it. Lines are split
across writes and notifications freely; reassemble on `\n`. A command's reply
goes back the way the command came (the UART log sees it too); events go to
both. Lines the TX buffer (8 KB) cannot take whole are dropped, never cut.
Adding the service bumped the GATT layout to version 2, so bonded hosts get a
Service Changed indication on their next connection.

## Requests

```
[id] command arg1 arg2 ...
```

`id` is an optional decimal number echoed in the response. Lines are
newline-terminated; partial reads are buffered until the newline.

## Responses and events

Every machine-readable line starts with `@` followed by one JSON object:

```
@{"id":7,"ok":true,"result":{...}}
@{"id":8,"ok":false,"error":"slot must be 1-6"}
@{"evt":"connected","seq":42,"t":123456,"slot":1,...}
```

Any other line is human-readable log output. Never parse it.

Router events carry a monotonic `seq`. The last 96 are kept on the device and
can be fetched with `events SINCE`, so a tool that attaches late can catch up.

## Router commands

Slot numbers are 1–6 everywhere.

| Command | Result |
|---|---|
| `hello` | `{role:"router", fw, build, uptime_ms, protocol}` |
| `state` | link phase, connection, all six slots (name, colour, label, address, bond, receiver), input state (incl. `hotkeys_off_ms` left in a bypass, `previous_slot`), USB summary, config |
| `help` | the commands, on one line |
| `stats [reset]` | counters, scheduler stats, ingress→notify latency histograms |
| `events [since]` | `{oldest, events:[...], next}` |
| `history` | last 24 reports sent over BLE with per-report latency |
| `usb` | every HID interface with its counters (reports, undecoded, LED writes/failures) |
| `select N` | switch to slot N (commits immediately) |
| `next` | next slot (commits immediately) |
| `pair [auto\|keyboard\|none]` | pair the current slot; IO capability for the attempt |
| `cancel` | close the pairing window |
| `clear [N]` | clear slot N (default current); rotates its address, keeps its label |
| `label N [TEXT]` | set slot N's label (UTF-8, up to 32 bytes; empty clears). Labels are never advertised |
| `swap A B` | exchange slots A and B: identity, bond, receiver binding and label move together, so hosts follow their bond to the new number. The active slot follows its device, and a live connection is kept. Refused while pairing or binding a receiver |
| `passkey DIGITS` | submit a passkey while one is requested |
| `receivers` | radio state, router MAC, input→radio latency, and per bound receiver: online, dozing, temperature (`temp_c`), transmit power in use (`tx_dbm`), radio rate (`mbps`), RSSI, USB state, LEDs, frames, losses, auth failures, replays, stale echoes, delivery time |
| `stalls [reset]` | deliveries to the active receiver that took over 30 ms, with their causes; see [receivers.md](receivers.md#router-integration) |
| `telemetry [since]` | compact counters for a long-running log, with the newest stalls after the first `since`; what the slot manager's diagnostics log samples |
| `rate auto\|1\|6\|12\|24` | radio rate to the active receiver in Mbit/s, until the next boot; `auto` (default) picks it |
| `bench` | times encrypting a frame, back to back (stops input for about 0.1 s) |
| `receiver issue N MAC` | bind slot N (must be empty) to the receiver with that MAC; returns `{bind: HEX}` for the receiver's `bind` command. Wired benches only: the blob contains the key |
| `inject key USAGE [MODS]` | tap a key (press + release) through the input pipeline |
| `inject keys MODS [K1..K6]` | set held keys (`inject keys 0` releases) |
| `inject text TEXT` | type ASCII; `\n` is Enter |
| `inject mouse DX DY [WHEEL] [BUTTONS]` | one mouse sample |
| `inject click BUTTONS` | press + release mouse buttons |
| `inject consumer USAGE` | tap a consumer usage |
| `inject release` | release everything injected |
| `config [KEY VALUE]` | read, or change and persist, the config; returns all of it. Keys: `extra_buttons consumer\|mouse`, `settle_ms N`, `cooldown_ms N`, `hotkey_tap` / `hotkey_double_tap` / `hotkey_hold` `previous\|next\|bypass\|pair_clear\|none`, `hotkey_digits on\|off`, `hotkey_keys both\|scroll_lock\|pause` |
| `receiver power N low\|default\|high` | slot N's receiver transmits at 9, 12 or 15 dBm (kept with its binding, so it follows swaps; sent to the receiver in every frame) |
| `color N NAME` | set slot N's colour (`red green blue white cyan orange purple magenta`), which also renames it `HIDRTR_<COLOUR>_<N>`; refused if another slot has it |
| `reboot` | restart |
| `factory_reset confirm` | wipe every slot (all addresses rotate) and restart |

Injected input goes through exactly the same pipeline as USB input (control
keys, masks, passkey capture). It is a separate source, so it never collides
with a real keyboard's state.

## Router events

`boot`, `ble_ready`, `ble_reset`, `identity`, `advertising`, `connected`,
`disconnected` (with `reason`, `hci` and the controller's `drop` reason),
`encryption`, `host_bond_mismatch`, `passkey_requested`, `passkey_typing`,
`passkey_submitted`, `passkey_capture`, `passkey_display`, `pairing_cancelled`
(`by: "escape"`), `numeric_comparison_rejected`, `pairing_window_open`,
`pairing_window_closed`, `pairing_complete`, `pairing_failed`, `bond_stored`,
`bond_deleted`, `bond_rejected`, `repeat_pairing`, `subscribe`,
`service_changed`, `conn_params`, `led_output`, `protocol_mode`,
`releasing`, `slot_selected`, `slot_cleared`, `control` (`action`: `next`, `select`,
`previous`, `pair`, `clear`; `target`/`slot`), `hotkeys` (`enabled`; `seconds` when a
bypass starts), `slot_color`, `receiver_power` (`slot`, `power`, `dbm`), `button`,
`usb_attached`, `usb_detached`, `usb_error`, `slot_labelled`, `slots_swapped` (`a`, `b`,
`active_slot`), `receiver_attached` (with `result`:
`binding`, `already_bound`, `refused`, `busy`, `unreadable`,
`radio_unavailable`, `bind_not_started`), `receiver_bound`,
`receiver_bind_failed`, `receiver_online`, `receiver_offline`. `led_output`
carries `via: "receiver"` when the LEDs came from a receiver's computer.

Keyboard trouble is reported without naming the key, so it can be logged:
`key_repeat` (`source`, `gap_ms`: the same key was pressed again within 40 ms of
its release, faster than a finger), `key_long_hold` and `key_long_hold_end`
(`source`, `ms`: held for 30 s, by a game or because it is stuck), and
`key_held_at_unplug` (`source`, `keys`, `ms`, `quiet_ms`: a keyboard was
unplugged with keys down). `usb_error` (`source`) means the USB driver gave up on
an interface: it stays silent, holding what it held, until replugged.

## Harness commands

| Command | Result |
|---|---|
| `hello` | `{role:"harness", ...}` |
| `state` | connection, IO capability, privacy, autoconnect target, bonds, next report seq |
| `scan [S]` | results with name, address, `connectable`, `discoverable` |
| `connect NAME\|ADDR [TIMEOUT_S]` | scan, open, pair if needed; returns when the HID device is open |
| `disconnect` | close the HID connection |
| `unbond all\|ADDR` | forget bonds (simulates "remove device" on a host) |
| `io display\|kbddisp\|none\|keyboard` | IO capability for the next pairing |
| `passkey N` | answer a passkey request (when `io keyboard`) |
| `privacy on\|off` | use resolvable private addresses like iOS/Android |
| `autoconnect ADDR\|off` | reconnect whenever the bonded device advertises |
| `reports [since]` | received input reports with timestamps |
| `stream on\|off` | also emit an `input` event per report |
| `led BITS` | write the keyboard LED output report |
| `reboot` | restart |

Harness events: `boot`, `passkey`, `passkey_request`, `numeric_comparison`,
`auth_complete`, `open`, `open_failed`, `close`, `privacy`,
`autoconnect_attempt`, `input` (when streaming).

## Receiver commands

| Command | Result |
|---|---|
| `hello` | `{role:"receiver", fw, mac, bound, slot}` |
| `state` | binding, epoch, router online, selected, RSSI, USB (mounted, suspended, remote wakeup, LEDs, boot mouse), counters, power (mode, dozing, doze_pct, cpu_mhz, temp_c) |
| `events [since]` | as on the router |
| `reports [since]` | USB reports handed to the computer: `{seq, t, kind: k\|m\|c, data}` |
| `bind HEX` | bind with a blob from the router's `receiver issue` |
| `unbind` | forget the binding (releases everything first) |
| `config led_order rgb\|grb` | LED colour order (persisted) |
| `config power eco\|full` | eco (default): the radio dozes when not needed; full: always listening (persisted) |
| `bootloader` | reboot into ROM download mode on the native USB port |
| `reboot` | restart |

Receiver events: `boot`, `bound`, `bind_failed`, `unbound` (`via`: `usb`,
`console`, `router`, `button`), `router_online`, `router_offline`,
`selected`, `deselected`, `wake_host`, `download_mode`, `doze`, `awake`, `tx_power`,
`slot_changed` (`from`, `slot`, `color`).
