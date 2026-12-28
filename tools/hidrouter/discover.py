"""Find the router and harness boards by asking them, not by COM number.

COM numbers move around (the exploration pass lost COM10 several times), so
every candidate USB serial port is opened without touching DTR/RTS and sent
`hello`. The reply names the role. Environment variables HIDRTR_ROUTER_PORT,
HIDRTR_HARNESS_PORT and HIDRTR_RECEIVER_PORT override discovery.

Receivers have no UART bridge: their console is the TinyUSB CDC port on the
native USB connector (Espressif VID). There can be several.
"""

from __future__ import annotations

import os
from typing import Dict, List, Optional, Tuple

from serial.tools import list_ports

from .link import DeviceError, LinkTimeout, SerialLink

# USB-UART bridges used on ESP32-S3 dev boards (CH343, CH340, CP210x, FTDI).
_BRIDGE_VIDS = {0x1A86, 0x10C4, 0x0403}
ESPRESSIF_VID = 0x303A
RECEIVER_PID = 0x8352  # router_core/dongle_protocol.hpp kReceiverPid
ROM_DOWNLOAD_PID = 0x1001  # USB-Serial-JTAG: ROM download mode / unflashed board
_ENV = {"router": "HIDRTR_ROUTER_PORT", "harness": "HIDRTR_HARNESS_PORT", "receiver": "HIDRTR_RECEIVER_PORT"}


def candidate_ports() -> List[str]:
    return [p.device for p in list_ports.comports()
            if p.vid in _BRIDGE_VIDS or (p.vid == ESPRESSIF_VID and p.pid == RECEIVER_PID)]


def rom_download_ports() -> List[str]:
    return [p.device for p in list_ports.comports() if p.vid == ESPRESSIF_VID and p.pid == ROM_DOWNLOAD_PID]


def find_receivers() -> List[Tuple[str, Dict]]:
    """Every receiver console found, with its hello (mac, bound, slot)."""
    found = []
    for port in candidate_ports():
        info = probe(port)
        if info and info.get("role") == "receiver":
            found.append((port, info))
    return found


def probe(port: str, timeout: float = 1.5) -> Optional[Dict]:
    try:
        with SerialLink(port) as link:
            return link.request("hello", timeout=timeout)
    except (OSError, LinkTimeout, DeviceError):
        return None


def find_all() -> Dict[str, str]:
    roles: Dict[str, str] = {}
    for port in candidate_ports():
        info = probe(port)
        if info and "role" in info:
            roles.setdefault(info["role"], port)
    return roles


def find(role: str) -> str:
    override = os.environ.get(_ENV[role])
    if override:
        return override
    roles = find_all()
    if role not in roles:
        seen = ", ".join(f"{r}={p}" for r, p in roles.items()) or "nothing"
        raise RuntimeError(
            f"no {role} board answered hello (found {seen}; candidates {candidate_ports()}). "
            f"Is it plugged in and flashed? Set {_ENV[role]} to override."
        )
    return roles[role]
