"""Multi-step flows shared by the CLI and the hardware test suite."""

from __future__ import annotations

import threading
import time
from typing import Dict

from .devices import Harness, Receiver, Router, wait_until


def pair_slot(router: Router, harness: Harness, slot: int, *, via: str = "keyboard", timeout: float = 60.0) -> Dict:
    """Pairs the harness with `slot` from a clean state on both sides.

    via="keyboard": the passkey shown by the harness is typed through the
    router's injected-keyboard path, exercising the same capture code a real
    USB keyboard uses. via="console": submitted with the `passkey` command.
    """
    harness.autoconnect(None)
    if harness.state()["connected"]:
        harness.disconnect()
        time.sleep(0.5)
    harness.unbond_all()

    router.select(slot)
    since_router = router.mark()
    since_harness = harness.mark()
    router.pair("keyboard")
    router.wait_event("advertising", since=since_router, where=lambda e: e.get("pairing") and e.get("slot") == slot)

    name = router.slot(slot)["name"]
    # connect blocks on the harness until the HID device is open; run the
    # passkey relay from events while it waits.
    result: Dict = {}
    error: Dict = {}

    def connect() -> None:
        try:
            result.update(harness.connect(name, timeout_s=int(timeout)))
        except Exception as exc:  # surfaced below
            error["exc"] = exc

    thread = threading.Thread(target=connect, daemon=True)
    thread.start()
    passkey_event = harness.wait_event("passkey", since=since_harness, timeout=timeout)
    router.wait_event("passkey_requested", since=since_router, timeout=10)
    code = passkey_event["passkey"]
    if via == "keyboard":
        router.type_text(code + "\\n")
    else:
        router.passkey(code)
    thread.join(timeout + 20)
    if "exc" in error:
        raise error["exc"]
    router.wait_event("bond_stored", since=since_router, timeout=15, where=lambda e: e.get("slot") == slot)
    router.wait_encrypted(slot, timeout=15)
    return {"peer": result.get("peer"), "passkey": code, "slot": router.slot(slot)}


def wait_subscribed(router: Router, timeout: float = 10.0) -> Dict:
    def check():
        state = router.state()
        subs = state["conn"].get("subscribed", {})
        return state if subs.get("keyboard") and subs.get("mouse") else None

    return wait_until(check, timeout, 0.2, "keyboard and mouse subscriptions")


def bind_receiver(router: Router, receiver: Receiver, slot: int, timeout: float = 10.0) -> Dict:
    """Binds `receiver` to `slot` through both consoles (the bench equivalent of
    plugging the receiver into the router's USB port). Clears the slot, and any
    slot this receiver is bound to, first."""
    receiver.unbind()
    for info in router.state()["slots"]:
        if info["slot"] != slot and info.get("receiver_mac") == receiver.mac:
            router.clear(info["slot"])
    router.clear(slot)
    time.sleep(0.3)
    since = router.mark()
    issued = router.cmd(f"receiver issue {slot} {receiver.mac}")
    receiver.bind(issued["bind"])
    router.wait_event("receiver_online", since=since, timeout=timeout, where=lambda e: e.get("slot") == slot)
    return {"slot": slot, "mac": receiver.mac, "receiver": receiver.state()}
