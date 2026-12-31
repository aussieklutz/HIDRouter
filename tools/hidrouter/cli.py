"""Command-line entry point: python -m hidrouter <command> ...

  ports                         which board is on which serial port
  router CMD...                 send one command to the router, print the result
  harness CMD...                send one command to the harness
  receiver CMD... [--port P]    send one command to a receiver (first found)
  watch [router|harness|both]   stream events from the boards (Ctrl+C to stop)
  pair SLOT [--console]         pair the harness with a slot end to end
  flash router|harness|receiver build and upload firmware to the discovered port
  bind SLOT                     bind the attached receiver to SLOT over the consoles
  guided                        human-in-the-loop check of a real keyboard and mouse
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

from . import artifacts, discover, flows
from .devices import Harness, Receiver, Router

REPO = Path(__file__).resolve().parents[2]


def _print(data) -> None:
    print(json.dumps(data, indent=2) if not isinstance(data, str) else data)


def cmd_ports(_args) -> int:
    roles = discover.find_all()
    candidates = discover.candidate_ports()
    for port in candidates:
        role = next((r for r, p in roles.items() if p == port), "-")
        print(f"{port:8} {role}")
    if not candidates:
        print("no USB serial bridges found")
    return 0


def cmd_device(args, cls) -> int:
    with cls(args.port) as device:
        _print(device.cmd(" ".join(args.command), timeout=args.timeout))
    return 0


def cmd_watch(args) -> int:
    run = artifacts.new_run("watch")
    devices = []
    if args.which in ("router", "both"):
        devices.append(Router(log_path=run / "router.log"))
    if args.which in ("harness", "both"):
        devices.append(Harness(log_path=run / "harness.log"))
    for device in devices:
        role = device.role

        def show(event, role=role):
            body = {k: v for k, v in event.items() if k not in ("_host_time",)}
            print(f"{time.strftime('%H:%M:%S')} {role:7} {json.dumps(body)}", flush=True)

        device.link.add_listener(show)
    print(f"watching ({run}); Ctrl+C to stop")
    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        pass
    finally:
        for device in devices:
            device.close()
    return 0


def cmd_pair(args) -> int:
    run = artifacts.new_run(f"pair_s{args.slot}")
    with Router(log_path=run / "router.log") as router, Harness(log_path=run / "harness.log") as harness:
        result = flows.pair_slot(router, harness, args.slot, via="console" if args.console else "keyboard")
        artifacts.write_json(run / "summary.json", result)
        _print(result)
    return 0


def _receiver_download_port(port: str) -> str:
    """Asks a running receiver to reboot into ROM download mode and returns the
    port the ROM enumerates as (its CDC console disappears)."""
    before = set(discover.rom_download_ports())
    if port in before:  # already in download mode
        return port
    try:
        with Receiver(port) as receiver:
            receiver.cmd("bootloader", timeout=3)
    except Exception as exc:  # not running our firmware: assume it is already in download mode
        print(f"{port}: no receiver console ({exc}); flashing it directly")
        return port
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        fresh = [p for p in discover.rom_download_ports() if p not in before] or discover.rom_download_ports()
        if fresh:
            return fresh[0]
        time.sleep(0.3)
    raise RuntimeError("the receiver did not come back in download mode; hold BOOT, tap RESET and pass --port")


def _slot_manager(action: str) -> bool:
    """Ask a running hidrouter-ui to `release` the router's port or `reconnect`."""
    if sys.platform == "win32":
        config = Path(os.environ.get("APPDATA", ""))
    elif sys.platform == "darwin":
        config = Path.home() / "Library" / "Application Support"
    else:
        config = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config")
    try:
        url = json.loads((config / "hidrouter-ui" / "instance.json").read_text())["url"]
        base, token = url.split("/#t=")
        request = urllib.request.Request(f"{base}/api/{action}", data=b"", headers={"X-Token": token})
        with urllib.request.urlopen(request, timeout=3) as response:
            return response.status == 200
    except (OSError, ValueError, KeyError):
        return False  # not running, or an older version


def cmd_flash(args) -> int:
    released = args.role == "router" and _slot_manager("release")
    if released:
        print("the slot manager released the router's port")
        time.sleep(1)
    try:
        return _flash(args)
    finally:
        if released:
            _slot_manager("reconnect")


def _flash(args) -> int:
    port = args.port or discover.find(args.role)
    if args.role == "receiver":
        port = _receiver_download_port(port)
    project = REPO / "firmware" / args.role
    command = [sys.executable, "-m", "platformio", "run", "-d", str(project), "-e", args.role,
               "-t", "upload", "--upload-port", port]
    print(" ".join(command))
    result = subprocess.call(command)
    if result == 0 and args.role == "receiver":
        # esptool's RTS reset over USB-Serial-JTAG keeps the latched strapping (download
        # mode after BOOT+RESET); a watchdog reset re-samples GPIO0 and starts the app.
        # After a `bootloader` reboot the RTS reset already started it and the port is gone.
        time.sleep(2)
        if port in discover.rom_download_ports():
            subprocess.call([sys.executable, "-m", "esptool", "--port", port, "--before", "no-reset",
                             "--after", "watchdog-reset", "chip-id"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return result


def cmd_bind(args) -> int:
    run = artifacts.new_run(f"bind_s{args.slot}")
    with Router(log_path=run / "router.log") as router, \
            Receiver(args.port, log_path=run / "receiver.log") as receiver:
        result = flows.bind_receiver(router, receiver, args.slot)
        artifacts.write_json(run / "summary.json", result)
        _print(result)
    return 0


def cmd_guided(args) -> int:
    from .guided import run_guided

    return run_guided(args.areas)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(prog="hidrouter", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)

    sub.add_parser("ports").set_defaults(func=cmd_ports)
    for name, cls in (("router", Router), ("harness", Harness), ("receiver", Receiver)):
        p = sub.add_parser(name)
        p.add_argument("command", nargs="+")
        p.add_argument("--port")
        p.add_argument("--timeout", type=float, default=10.0)
        p.set_defaults(func=lambda a, cls=cls: cmd_device(a, cls))

    p = sub.add_parser("watch")
    p.add_argument("which", nargs="?", default="both", choices=["router", "harness", "both"])
    p.set_defaults(func=cmd_watch)

    p = sub.add_parser("pair")
    p.add_argument("slot", type=int, choices=range(1, 7))
    p.add_argument("--console", action="store_true", help="submit the passkey with the passkey command")
    p.set_defaults(func=cmd_pair)

    p = sub.add_parser("flash")
    p.add_argument("role", choices=["router", "harness", "receiver"])
    p.add_argument("--port")
    p.set_defaults(func=cmd_flash)

    p = sub.add_parser("bind")
    p.add_argument("slot", type=int, choices=range(1, 7))
    p.add_argument("--port", help="receiver console port (default: the first receiver found)")
    p.set_defaults(func=cmd_bind)

    p = sub.add_parser("guided")
    p.add_argument("--areas", nargs="+", default=["top"], help="surfaces to check (default: top only)")
    p.set_defaults(func=cmd_guided)

    args = parser.parse_args(argv)
    return args.func(args)
