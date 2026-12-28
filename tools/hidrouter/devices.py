"""Typed clients for the router and the harness.

Slot numbers are 1-6 everywhere in this API, matching the advertised names
HIDRTR_<COLOUR>_<N> (defaults in SLOT_NAMES).
"""

from __future__ import annotations

import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

from . import discover
from .link import LinkTimeout, SerialLink


def wait_until(predicate: Callable[[], Any], timeout: float, interval: float = 0.1, what: str = "condition") -> Any:
    deadline = time.monotonic() + timeout
    while True:
        value = predicate()
        if value:
            return value
        if time.monotonic() > deadline:
            raise LinkTimeout(f"timed out after {timeout}s waiting for {what}")
        time.sleep(interval)



# Default names; `color N NAME` changes a slot's colour and with it its name.
SLOT_NAMES = ["HIDRTR_RED_1", "HIDRTR_GREEN_2", "HIDRTR_BLUE_3", "HIDRTR_WHITE_4", "HIDRTR_CYAN_5", "HIDRTR_ORANGE_6"]

class Device:
    role = ""

    def __init__(self, port: Optional[str] = None, log_path: Optional[Path] = None) -> None:
        self.port = port or discover.find(self.role)
        self.link = SerialLink(self.port, log_path=log_path)
        try:
            info = self.link.request("hello")
        except Exception:
            self.link.close()
            raise
        if info.get("role") != self.role:
            self.link.close()
            raise RuntimeError(f"{self.port} is a {info.get('role')!r}, expected {self.role!r}")
        self.info = info

    def close(self) -> None:
        self.link.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    def cmd(self, command: str, timeout: float = 5.0) -> Any:
        return self.link.request(command, timeout=timeout)

    def state(self) -> Dict[str, Any]:
        return self.cmd("state")

    def mark(self) -> float:
        return self.link.mark()

    def wait_event(self, name: str, *, since: float, timeout: float = 10.0, where=None) -> Dict[str, Any]:
        return self.link.wait_event(name, since=since, timeout=timeout, where=where)

    def reboot(self, settle: float = 4.0) -> None:
        self.cmd("reboot")
        time.sleep(settle)
        wait_until(lambda: self._hello_ok(), 15, 0.5, f"{self.role} to come back")

    def _hello_ok(self) -> bool:
        try:
            self.link.request("hello", timeout=1)
            return True
        except LinkTimeout:
            return False


class Router(Device):
    role = "router"

    def slot(self, number: int) -> Dict[str, Any]:
        return self.state()["slots"][number - 1]

    def select(self, number: int) -> None:
        self.cmd(f"select {number}")

    def pair(self, io: str = "auto") -> None:
        self.cmd(f"pair {io}")

    def clear(self, number: Optional[int] = None) -> None:
        self.cmd("clear" if number is None else f"clear {number}")

    def passkey(self, code: str) -> None:
        self.cmd(f"passkey {code}")

    def type_text(self, text: str) -> None:
        self.cmd(f"inject text {text}", timeout=10)

    def tap(self, usage: int, modifiers: int = 0) -> None:
        self.cmd(f"inject key {usage:#04x} {modifiers:#04x}")

    def move(self, dx: int, dy: int, wheel: int = 0, buttons: int = 0) -> None:
        self.cmd(f"inject mouse {dx} {dy} {wheel} {buttons}")

    def stats(self, reset: bool = False) -> Dict[str, Any]:
        return self.cmd("stats reset" if reset else "stats")

    def device_events(self, since_seq: int = 0) -> Dict[str, Any]:
        return self.cmd(f"events {since_seq}")

    def wait_phase(self, phase: str, timeout: float = 10.0, slot: Optional[int] = None) -> Dict[str, Any]:
        def check():
            s = self.state()
            link = s["link"]
            if link["phase"] == phase and (slot is None or link["active_slot"] == slot):
                return s
            return None

        return wait_until(check, timeout, 0.2, f"router phase {phase}")

    def receivers(self) -> Dict[str, Any]:
        return self.cmd("receivers")

    def receiver_online(self, slot: int) -> bool:
        return any(r["slot"] == slot and r["online"] for r in self.receivers()["slots"])

    def wait_encrypted(self, slot: int, timeout: float = 30.0) -> Dict[str, Any]:
        def check():
            s = self.state()
            conn = s["conn"]
            return s if conn.get("up") and conn.get("encrypted") and conn.get("slot") == slot else None

        return wait_until(check, timeout, 0.2, f"encrypted connection on slot {slot}")


class Receiver(Device):
    """A USB receiver, through its CDC console (on the computer it is plugged into)."""

    role = "receiver"

    @property
    def mac(self) -> str:
        return self.info["mac"]

    def bind(self, blob: str) -> None:
        self.cmd(f"bind {blob}")

    def unbind(self) -> None:
        self.cmd("unbind")

    def reports(self, since: int = 0) -> Dict[str, Any]:
        return self.cmd(f"reports {since}")

    def next_report(self) -> int:
        return self.reports(1 << 30)["next"]

    def all_reports(self, since: int) -> List[Dict[str, Any]]:
        """Every report from `since` on; one reply holds only about 55."""
        collected: List[Dict[str, Any]] = []
        while True:
            page = self.reports(since)
            collected.extend(page["reports"])
            if not page["reports"]:
                return collected
            since = page["next"]

    def wait_reports(self, since: int, count: int, timeout: float = 5.0,
                     where: Optional[Callable[[Dict[str, Any]], bool]] = None) -> List[Dict[str, Any]]:
        collected: List[Dict[str, Any]] = []

        def check():
            nonlocal since
            page = self.reports(since)
            collected.extend(r for r in page["reports"] if where is None or where(r))
            since = page["next"]
            return len(collected) >= count

        wait_until(check, timeout, 0.05, f"{count} USB report(s) from the receiver")
        return collected


class Harness(Device):
    role = "harness"

    def scan(self, seconds: int = 3) -> List[Dict[str, Any]]:
        return self.cmd(f"scan {seconds}", timeout=seconds + 5)["results"]

    def find(self, name: str, seconds: int = 3) -> Optional[Dict[str, Any]]:
        for result in self.scan(seconds):
            if result["name"] == name:
                return result
        return None

    def connect(self, target: str, timeout_s: int = 60) -> Dict[str, Any]:
        return self.cmd(f"connect {target} {timeout_s}", timeout=timeout_s + 15)

    def disconnect(self) -> None:
        self.cmd("disconnect")

    def unbond_all(self) -> int:
        return self.cmd("unbond all")["removed"]

    def autoconnect(self, address: Optional[str]) -> None:
        self.cmd(f"autoconnect {address}" if address else "autoconnect off")

    def reports(self, since: int = 0) -> Dict[str, Any]:
        return self.cmd(f"reports {since}")

    def next_report(self) -> int:
        return self.state()["next_report"]

    def wait_reports(self, since: int, count: int, timeout: float = 5.0) -> List[Dict[str, Any]]:
        collected: List[Dict[str, Any]] = []

        def check():
            nonlocal since
            page = self.reports(since)
            collected.extend(page["reports"])
            since = page["next"]
            return len(collected) >= count

        wait_until(check, timeout, 0.1, f"{count} input report(s) at the harness")
        return collected
