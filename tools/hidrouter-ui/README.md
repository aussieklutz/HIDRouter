# hidrouter-ui

A small local web UI for the HID Router's slots: see what each slot holds,
label and colour slots, drag one onto another to swap them, select, pair or
clear them, and configure the hotkeys.

It works with the Rust firmware over the same console protocol as the
C reference, over USB serial or Bluetooth.

```bash
cd tools/hidrouter-ui
go build -o hidrouter-ui.exe .
./hidrouter-ui.exe            # opens a browser tab
```

## How it reaches the router

1. **USB serial** first: the router's CH343 console, found by USB ID and a
   `hello` (`-port COM11` to pick one). Every slot can be managed.
2. **Bluetooth** otherwise: the router's serial GATT service through the slot
   this computer is paired with. Windows lists paired `HIDRTR_*` devices; a
   connected router does not advertise, so nothing is scanned (`-ble
   AA:BB:CC:DD:EE:FF` to pick one). Only the active slot's bonded host can use
   it, so switching to, pairing or clearing another slot disconnects the tool;
   the page asks first.

`-mode serial|ble` forces one. The link is re-established when it drops.
`-demo` runs against a simulated router (no hardware; its slots and
addresses are invented), `-no-browser` starts without opening a tab, and `-version`
prints the version.

## One backend

The backend records its page (with the token) in the user config directory
(`%APPDATA%\hidrouter-ui\instance.json`). A launch first checks that record:

- the backend there answers with its token: open another browser tab on it
  and exit;
- nothing answers: the record is stale; delete it and start clean on
  `127.0.0.1:47812` (or any free local port if something else holds that one;
  the new record says where).

`-listen` picks the preferred port.

## Diagnostics log

Off until you turn it on, with **Keep a log** in the page or on the command line:

| | |
|---|---|
| `-log on` | on, and remembered for later launches |
| `-log off` | off, and remembered |
| `-log once` | on until the program ends; the remembered setting stays |

If the program is already running, these change that one and exit; otherwise it
starts as usual (add `-background` for no page). When on, it records the router's
health in the background, for problems that only show up now and then:

- every 30 s, the `telemetry` counters: delivery times, lost frames, errors;
- each slow delivery (over 30 ms) with its likely cause;
- events such as USB errors, reconnects, and stuck or doubled keys.

**Something just went wrong** adds a full snapshot, with a note if you like.

It never records what you type. The router reports a stuck or doubled key
without saying which one, and only the events and fields listed in
`telemetry.go` are kept. Labels, addresses and the router's `history` are not.

Entries wait in memory and are written once a minute (a mark at once), one JSON
object per line. Each launch and each day starts a new file, and files older
than 14 days are deleted. They are in `logs`, in the program's own folder with
its settings:

| System | Folder |
|---|---|
| Windows | `%APPDATA%\hidrouter-ui` |
| Linux | `~/.config/hidrouter-ui` |
| macOS | `~/Library/Application Support/hidrouter-ui` |

`-log-summary` counts what each file holds. **Start with Windows** runs
`hidrouter-ui -background` at login: no browser tab, no window.

Only one program can use the router's serial port. **Release port for 3 min**,
or `hidrouter-ui -release`, frees it; `hidrouter flash` does so by itself.
Counters need USB: over Bluetooth only events are kept.

## Safety

- The server listens on 127.0.0.1 only, and each run has a random token (in
  the URL fragment, sent as `X-Token`), so other web pages cannot drive it.
- The UI may send only `state`, `select`, `next`, `pair`, `cancel`, `clear`,
  `label`, `swap`, `color`, `config`, `receivers` and `receiver power`.
  `factory_reset`, `inject`, `receiver issue` (it returns a link key) and the
  rest stay on the developer console.

## Build notes

No cgo: `go.bug.st/serial` and `tinygo.org/x/bluetooth` (WinRT on Windows,
BlueZ on Linux). macOS builds need cgo for CoreBluetooth.
