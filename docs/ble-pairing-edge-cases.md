# Bluetooth LE Pairing, Re-pairing And Context Switching: Edge Cases

This is the edge-case catalogue the rebuild is designed against. Each entry
says what happens, why it matters for a six-identity HID router, and what the
firmware does about it. "Host" means the computer, phone or tablet; "router"
means this device.

Sources consulted are listed at the end. Some behaviours (especially per-OS
quirks) come from field experience in the exploration pass rather than from a
specification. Those are marked *(observed)*.

The Rust link controller (v0.0.2) implements the same rules, phases and drop
reasons, so these cases apply unchanged to the Rust router.

## A. Identity and addressing

### A1. Each slot is a separate Bluetooth device
Each slot advertises with its own static random address and its own GAP
device name (`HIDRTR_<COLOUR>_<N>`, after the slot's LED colour, e.g. `HIDRTR_BLUE_3`). To the host these are six unrelated
devices. That gives us useful properties for free:
- the same computer can be paired to several slots, for example a dual-boot
  PC where Windows and Linux share one Bluetooth adapter address but hold
  different keys
- one host's bond never collides with another's

### A2. The address must be valid static random
The top two bits of the most significant byte must be `11`. The remaining 46
bits must be neither all zeros nor all ones. The router generates one from
`esp_random()` and checks both rules.

### A3. Clearing a slot must change its address
If a slot is cleared but keeps its address, the host still has an LTK for that
address. On the next connection it will try to encrypt (the router has no key,
so it replies "key missing") or start a pairing the router treats as a repeat.
Results vary by OS:

- Windows typically fails with a "Try connecting your device again" or a
  driver error. *(observed)*
- iOS/macOS show "Pairing unsuccessful" until the user forgets the device.
- Linux/BlueZ logs `Authentication Failed (0x05)`.

The router therefore **rotates the slot address on every clear**. The host's
stale entry then points at an address nobody uses any more.

### A4. Hosts that use resolvable private addresses (RPAs)
iOS, macOS and Android connect from an RPA that changes about every 15 minutes.
NimBLE looks up keys by the peer address it has, which is only an identity
address if the controller's resolving list resolved it. The router sidesteps
this: each slot holds **exactly one** peer, so the slot store returns that
peer's record whatever address the lookup uses. Security is unchanged,
because a peer without the LTK still cannot encrypt the link.

### A5. The router does not use privacy for its own address
The router does not distribute its IRK (key distribution is ENC only). If six
identities shared one local IRK, a host could link them, and some host stacks
deduplicate bonds by IRK. With no IRK, each slot stands alone.

## B. Pairing

### B1. Choosing the IO capability
The router has a keyboard (the attached USB one) but no display.

- With a USB keyboard attached, it advertises **KeyboardOnly** and requires
  MITM. Most hosts are KeyboardDisplay, so this gives *passkey entry*: the
  host shows six digits and the user types them on the attached keyboard.
  This is the same as any real Bluetooth keyboard.
- With no keyboard (mouse only), it falls back to **NoInputNoOutput**, which
  means Just Works.
- Tools can force either (`pair io=keyboard|none`).

The exploration build used KeyboardDisplay. Against a KeyboardDisplay host
under LE Secure Connections that selects *numeric comparison*. The router then
auto-accepted (no real MITM protection). In other combinations it "displayed"
a passkey only to its own log.

### B2. The SMP 30-second timeout
Each step of the Security Manager protocol must finish within 30 s, and after
a timeout no further SMP traffic is allowed on that link. A user typing a
passkey slowly can hit it. The router treats a pairing failure or timeout as
"drop the link and keep advertising in pairing mode". The user can retry
without touching the button again, until the pairing window (120 s) closes.

### B3. Passkey entry details
- Only newly pressed digits count. Held keys, rollover and key repeat do not
  add digits.
- Top-row and keypad digits both work. Shifted digits still count as digits.
- Backspace deletes a digit. Escape cancels pairing and drops the link.
- Enter submits only when exactly six digits have been typed. A partial code is
  never submitted.
- While a passkey is pending, keystrokes go to the passkey buffer and nowhere
  else (the link is not encrypted yet anyway).
- The tooling path `passkey 123456` submits directly. `inject text 123456\n`
  exercises the real keyboard capture path.

### B4. Host pairs but does not bond
If encryption completes without the bonded flag, the router has nothing to
reconnect with. It does not mark the slot paired. It reports
`pairing_failed reason=not_bonded` and stays in pairing mode.

### B5. Foreign host on an occupied slot
In reconnect mode (slot paired, not pairing) the router:
- advertises connectable but **not discoverable**, so the slot does not appear
  in other hosts' "add device" lists
- rejects any pairing request. NimBLE is built with `MAX_BONDS=1`, so a new
  bond trips the store-full check. The status callback refuses it, and a
  repeat-pairing event outside the pairing window is ignored.
- disconnects any connection that has not encrypted with the slot's bond
  within 10 s

### B6. Host forgot the router but the router still has the bond
The host can only re-pair if it can find the slot, and an occupied slot is not
discoverable (B5). Recovery is the normal user flow: long-press clears the slot
(rotating its address, A3), and a second long-press pairs it.

### B7. Repeat pairing from the same peer inside the pairing window
This can happen if the user clicks "pair" twice on the host. NimBLE raises
`REPEAT_PAIRING`. Inside the window the router deletes the half-made bond and
retries. Outside the window it ignores the request.

### B8. Pairing window
Pairing mode lasts 120 s. When it expires: if a pairing connection is open but
not yet bonded, drop it. Return to reconnect mode if the slot is paired,
otherwise idle.

### B9. Disconnect during pairing
Some hosts (iOS in particular) pair, disconnect, then reconnect to discover
services. *(observed in the exploration pass as "disconnect while pairing")*
The slot counts as paired as soon as the bond is written, not when some later
connection settles. A disconnect after the bond write is a normal reconnect.

## C. Reconnect and the GATT database

### C1. CCCDs must survive per slot
Bonded hosts (Windows, iOS) do not re-write Client Characteristic
Configuration descriptors on reconnect. If the subscription is not restored
from storage, the link comes up encrypted but no input reports arrive
("connected but dead"). CCCDs live in the slot record (lesson 2), and NimBLE
re-applies them after encryption.

### C2. Hosts cache the GATT table
Windows, iOS and Android cache service and attribute handles per bonded
device. If a firmware update changes the attribute layout, the host uses stale
handles: wrong reports, or nothing. The router:
- includes the GATT service with Service Changed
- records a GATT layout version in each slot record
- on encrypted reconnect, if the slot's recorded version differs from the
  firmware's, indicates Service Changed for the whole handle range and
  updates the record

### C3. Do not send reports before the link is encrypted and subscribed
Reports sent earlier leak keystrokes in clear text, or are discarded by the
host. The scheduler only runs when `encrypted && subscribed(report)`.

### C4. Encryption failure on reconnect
HCI reasons `0x06` (PIN or key missing) and `0x3D` (MIC failure) mean the host
and router disagree about keys. The router reports `host_bond_mismatch` with
the slot number, keeps its own bond, and keeps advertising. The fix is
user-driven: clear and re-pair.

### C5. Connection parameters
Hosts start with their own interval (Windows often 7.5–15 ms, iOS 15–30 ms).
About 2 s after encryption (to let service discovery finish) the router
requests a 15 ms interval: min = max = 15 ms, latency 0, supervision timeout
4 s. That satisfies Apple's rules (interval a multiple of 15 ms, timeout 2–6 s,
`max × (latency + 1) × 3 < timeout`). If the host rejects it, the router asks
once for 15–30 ms. The interval in use is reported in `state`.

### C6. Advertising cadence
- Fast advertising (20–30 ms) for 30 s after a slot becomes active, so a
  switched-to host reconnects quickly.
- Then 150–200 ms indefinitely, so a host that comes into range later still
  finds it.
- Pairing mode is always fast.

## D. Changing context (slot switching)

### D1. Disconnect, wait, cooldown, then switch
The identity (address, name, store pointer) changes only when there is no
connection and no advertising. Sequence: release all → terminate → wait for
the `DISCONNECT` event (watchdog 3 s) → 250 ms cooldown → apply identity →
advertise.

### D2. Latest request wins
Presses during a transition update the target. Only the final target is
advertised. Button presses and "next slot" hotkeys have a 500 ms settle time,
so stepping from S1 to S4 does not briefly connect S2 and S3. Direct selection
(`Scroll Lock + 4`, `select 4`) and "previous slot" (a Scroll Lock tap by
default) commit immediately.

### D3. Release everything on the old host
Before terminating, the router sends an empty keyboard report, a
zero-buttons mouse report and an empty consumer report. Hosts *usually* release
keys on disconnect, but not always. macOS has been seen keeping a modifier
"held". *(observed)*

### D4. Mask held keys on the new host
Keys and buttons held when the switch commits are masked until physically
released, then forwarded normally on the next press. The chord digit in
`Scroll Lock + 2` is consumed, including its release.

### D5. Lock LEDs follow the slot
The router caches each slot's last LED output report and pushes it to the USB
keyboard when that slot becomes active. If the slot has never been connected,
it sends "all off". The host normally sends its real state shortly after it
reconnects.

### D6. Pause behaves differently from Scroll Lock
Many keyboards send Pause as an instant make and break pair (inherited from
PS/2 scan-code behaviour). "Hold Pause + digit" therefore does not work on
those boards. Scroll Lock is the reliable chord key, and the documentation
says so.

### D7. USB device unplugged mid-press
A detached source's keys and buttons are released in the merged state, so the
host sees the release.

## E. Things the router deliberately does not do

- No directed advertising. Hosts that use RPAs often ignore it, and
  undirected fast advertising reconnects quickly enough.
- No Classic (BR/EDR) HID. LE only.
- No more than one simultaneous host connection. One active slot at a time is
  the product model.

## Sources

- Apple, *Accessory Design Guidelines* (Bluetooth LE connection parameter
  rules) and QA1931 "Using the correct Bluetooth LE Advertising and Connection
  Parameters for a stable connection":
  https://developer.apple.com/library/archive/qa/qa1931/_index.html
- Silicon Labs, "Selecting Suitable Connection Parameters for Apple Devices":
  https://docs.silabs.com/bluetooth/8.3.0/mobile-apps-suitable-connection-parameters
- Apple Developer Forums, "HID over GATT connection interval down to 11.25 ms":
  https://developer.apple.com/forums/thread/796428
- Nordic DevZone, one-sided bond deletion prevents re-pairing:
  https://devzone.nordicsemi.com/f/nordic-q-a/121822/delete-one-side-bond-info-cannot-pair-again/537611
- Nordic DevZone, stale CCCD state after the client removes the bond:
  https://devzone.nordicsemi.com/f/nordic-q-a/121067/ble-stack-loads-old-cccd-values-after-removing-bonds-on-client-side-and-reconnect/534791
- BTstack dev list, re-bonding fails with DHKey check failure after one-sided
  deletion: https://groups.google.com/g/btstack-dev/c/_PCnqiR4ERE
- ESP-IDF issue 13403 (NimBLE CCCD persistence and the config store):
  https://github.com/espressif/esp-idf/issues/13403
- NimBLE host source in ESP-IDF 6.0.1: `ble_sm.c` (`ble_sm_persist_keys`,
  `ble_sm_chk_store_overflow`, `ble_sm_chk_repeat_pairing`) and `ble_store.h`
  (store callback contract)
- Bluetooth Core Specification Vol 3 Part H §3.4 (SMP timeout) and Vol 6 Part B
  §1.3.2.1 (static random address rules); HID over GATT Profile 1.0.
