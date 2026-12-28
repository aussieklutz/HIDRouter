"""Serial link to a router or harness board.

One line per message. Lines starting with '@' are JSON: either a response
({"id": n, "ok": ...}) or an event ({"evt": name, "seq": n, ...}). Anything
else is free-form log output. See docs/serial-protocol.md.

The port is opened with DTR and RTS held inactive so attaching a tool never
resets the board, and nothing here keeps a port open in the background: open
it, use it, close it.
"""

from __future__ import annotations

import itertools
import json
import threading
import time
from collections import deque
from pathlib import Path
from typing import Any, Callable, Deque, Dict, List, Optional

import serial

BAUD = 921600


class DeviceError(RuntimeError):
    """The device answered with ok=false."""


class LinkTimeout(TimeoutError):
    """No answer (or no matching event) in time."""


class SerialLink:
    def __init__(self, port: str, *, log_path: Optional[Path] = None, baud: int = BAUD) -> None:
        self.port = port
        self._serial = serial.Serial()
        self._serial.port = port
        self._serial.baudrate = baud
        self._serial.timeout = 0.05
        self._serial.dtr = False
        self._serial.rts = False
        self._serial.open()
        self._ids = itertools.count(1)
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._responses: Dict[int, Dict[str, Any]] = {}
        self._events: Deque[Dict[str, Any]] = deque(maxlen=5000)
        self._event_listeners: List[Callable[[Dict[str, Any]], None]] = []
        self._log_file = open(log_path, "a", encoding="utf-8") if log_path else None
        self._closed = False
        self._reader = threading.Thread(target=self._read_loop, name=f"link-{port}", daemon=True)
        self._reader.start()

    # -- lifecycle -------------------------------------------------------------
    def close(self) -> None:
        self._closed = True
        self._reader.join(timeout=1)
        try:
            self._serial.close()
        finally:
            if self._log_file:
                self._log_file.close()

    def __enter__(self) -> "SerialLink":
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    # -- reading ----------------------------------------------------------------
    def _read_loop(self) -> None:
        buffer = b""
        while not self._closed:
            try:
                chunk = self._serial.read(4096)
            except serial.SerialException:
                break
            if not chunk:
                continue
            buffer += chunk
            while b"\n" in buffer:
                raw, buffer = buffer.split(b"\n", 1)
                self._handle_line(raw.decode("utf-8", errors="replace").rstrip("\r"))

    def _handle_line(self, line: str) -> None:
        if self._log_file:
            self._log_file.write(f"{time.time():.6f} {line}\n")
            self._log_file.flush()
        if not line.startswith("@{"):
            return
        try:
            message = json.loads(line[1:])
        except json.JSONDecodeError:
            return
        message["_host_time"] = time.time()
        with self._cond:
            if "evt" in message:
                self._events.append(message)
                listeners = list(self._event_listeners)
            elif "id" in message:
                self._responses[int(message["id"])] = message
                listeners = []
            else:
                listeners = []
            self._cond.notify_all()
        for listener in listeners:
            listener(message)

    # -- requests ---------------------------------------------------------------
    def request(self, command: str, timeout: float = 5.0) -> Any:
        request_id = next(self._ids)
        self._serial.write(f"{request_id} {command}\n".encode("utf-8"))
        deadline = time.monotonic() + timeout
        with self._cond:
            while request_id not in self._responses:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise LinkTimeout(f"{self.port}: no response to {command!r} within {timeout}s")
                self._cond.wait(remaining)
            response = self._responses.pop(request_id)
        if not response.get("ok"):
            raise DeviceError(f"{self.port}: {command!r} failed: {response.get('error')}")
        return response.get("result")

    # -- events -----------------------------------------------------------------
    def add_listener(self, listener: Callable[[Dict[str, Any]], None]) -> None:
        with self._lock:
            self._event_listeners.append(listener)

    def events(self, name: Optional[str] = None, since_host_time: float = 0.0) -> List[Dict[str, Any]]:
        with self._lock:
            return [
                e
                for e in self._events
                if (name is None or e["evt"] == name) and e["_host_time"] >= since_host_time
            ]

    def mark(self) -> float:
        """A point in time to pass to wait_event/events as `since`."""
        return time.time()

    def wait_event(
        self,
        name: str,
        *,
        since: float,
        timeout: float = 10.0,
        where: Optional[Callable[[Dict[str, Any]], bool]] = None,
    ) -> Dict[str, Any]:
        deadline = time.monotonic() + timeout
        with self._cond:
            while True:
                for event in self._events:
                    if event["evt"] == name and event["_host_time"] >= since and (where is None or where(event)):
                        return event
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise LinkTimeout(f"{self.port}: no {name!r} event within {timeout}s")
                self._cond.wait(remaining)
