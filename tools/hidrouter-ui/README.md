# hidrouter-ui

A small local web UI for the HID Router's slots: see what each slot holds,
label and colour slots, drag one onto another to swap them, select, pair or
clear them, and configure the hotkeys. On Windows it can live in the tray.

It works with the Rust firmware over the same console protocol as the
C reference, over USB serial or Bluetooth.

```bash
cd tools/hidrouter-ui
go build -o hidrouter-ui.exe .
./hidrouter-ui.exe            # from a terminal: opens a browser tab, Ctrl+C ends it
```

## Terminal or tray

Run from a terminal, it stays there: it opens a browser tab, prints what it does,
and ends with Ctrl+C. The same goes when its output is sent to a file or another
program.

On Windows, a double click, a shortcut or **Start with Windows** puts it in the
tray instead (since 0.0.4), with no window and no browser tab. `-background` does
so from a terminal too. A notification says where it went, except with
`-background`, which login uses.

- The icon's **RTR** is in the active slot's colour, or grey without a router.
  Its tooltip names the slot and the link.
- Double-click it, or choose **Open**, for the page in your browser. Starting the
  program again does the same.
- **Console** shows the output a terminal would have, up to the newest 256 KB.
  Closing that window leaves the program running. The page's address in it holds
  the access token: leave it out of screenshots.
- **Quit** ends the program.

Windows may keep the icon behind the **^** arrow; drag it out to keep it in view.
Before Windows 11 24H2, a console window shows for a moment at the start. If it
cannot start, a message box says why.

Elsewhere there is no tray: `-background` just opens no page.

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
  (not with `-background` or `-no-browser`) and exit;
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
starts as usual (add `-background` for no page, and the tray on Windows). When
on, it records the router's health in the background, for problems that only show
up now and then:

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
`hidrouter-ui -background` at login, from where the program is now: after moving
it, untick and tick again.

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

`rsrc_windows_amd64.syso` holds the Windows icon and manifest, and `go build`
picks it up by itself. After changing `icon/` or `winres/`, run `go generate`.

No cgo: `go.bug.st/serial` and `tinygo.org/x/bluetooth` (WinRT on Windows,
BlueZ on Linux). The tray and its console window call Windows directly. macOS
builds need cgo for CoreBluetooth.
