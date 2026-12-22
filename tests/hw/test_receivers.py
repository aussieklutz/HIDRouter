"""Journeys for slots served by a USB receiver (docs/receivers.md).

The receiver is plugged into this PC. Its console lists every USB report it
handed to the computer, so these tests see exactly what the computer saw.
Binding goes through both consoles (flows.bind_receiver), the bench
equivalent of plugging the receiver into the router's USB port.
"""

from __future__ import annotations

import struct
import time

from hidrouter import Receiver, artifacts, discover, wait_until

KEY_A = 0x04
RELEASED = "00" * 8


def _is_key(usage):
    return lambda r: r["kind"] == "k" and r["data"][4:6] == f"{usage:02x}"


def _is_release(r):
    return r["kind"] == "k" and r["data"] == RELEASED


def _motion(reports):
    dx = dy = 0
    for r in reports:
        if r["kind"] == "m":
            _, x, y, _, _ = struct.unpack("<BhhbB", bytes.fromhex(r["data"]))
            dx += x
            dy += y
    return dx, dy


def _wait_selected(receiver, selected=True, timeout=3.0):
    wait_until(lambda: receiver.state()["selected"] == selected, timeout, 0.1, f"receiver selected={selected}")


def test_receiver_bind_and_type(router, receiver, bound_s3):
    state = receiver.state()
    assert state["bound"] and state["slot"] == 3
    assert router.state()["link"]["active_receiver"], "slot 3 is served by the receiver, not BLE"
    _wait_selected(receiver)

    start = receiver.next_report()
    router.tap(KEY_A)
    keyboard = receiver.wait_reports(start, 2, where=lambda r: r["kind"] == "k")
    assert keyboard[0]["data"][4:6] == "04", "key press reaches the computer"
    assert keyboard[-1]["data"] == RELEASED, "release reaches the computer"


def test_receiver_mouse_motion_adds_up(router, receiver, bound_s3):
    _wait_selected(receiver)
    start = receiver.next_report()
    for _ in range(40):
        router.move(3, -2)
    time.sleep(0.5)
    assert _motion(receiver.all_reports(start)) == (120, -80), "no motion lost or duplicated"


def test_switching_away_releases_held_key(router, receiver, bound_s3):
    _wait_selected(receiver)
    start = receiver.next_report()
    router.cmd(f"inject keys 0 {KEY_A}")
    receiver.wait_reports(start, 1, where=_is_key(KEY_A))

    start = receiver.next_report()
    router.select(1)
    receiver.wait_reports(start, 1, timeout=2, where=_is_release)
    _wait_selected(receiver, False)
    router.cmd("inject release")


def test_receiver_releases_when_router_goes_silent(router, receiver, bound_s3):
    """The failsafe for the stuck-key lesson: a wired USB computer only lets go
    of a key when the receiver says so."""
    _wait_selected(receiver)
    before = receiver.state()["stats"]["hold_releases"]
    start = receiver.next_report()
    router.cmd(f"inject keys 0 {KEY_A}")
    receiver.wait_reports(start, 1, where=_is_key(KEY_A))

    start = receiver.next_report()
    router.reboot()  # the radio stops mid-hold; returns once the router answers again
    receiver.wait_reports(start, 1, timeout=2, where=_is_release)
    assert receiver.state()["stats"]["hold_releases"] == before + 1


def test_clearing_the_slot_unbinds_the_receiver(router, receiver, bound_s3):
    since = receiver.mark()
    router.clear(3)
    receiver.wait_event("unbound", since=since, timeout=5, where=lambda e: e.get("via") == "router")
    assert not receiver.state()["bound"]
    assert not router.state()["slots"][2].get("receiver")


def test_receiver_reboot_relinks_with_fresh_epoch(router, receiver, bound_s3, run_dir):
    """After a reboot the receiver ignores frames that do not echo its new epoch
    (replay protection), so the link must re-learn it before input flows."""
    _wait_selected(receiver)
    port = receiver.port
    epoch_before = receiver.state()["epoch"]
    receiver.cmd("reboot")
    receiver.close()
    time.sleep(2)
    wait_until(lambda: discover.probe(port), 15, 0.5, "receiver console to come back")
    fresh = Receiver(port, log_path=run_dir / "receiver_after_reboot.log")
    try:
        state = wait_until(lambda: (s := fresh.state())["router_online"] and s, 5, 0.1, "router heard again")
        assert state["epoch"] > epoch_before
        start = fresh.next_report()
        router.tap(KEY_A)
        keyboard = fresh.wait_reports(start, 2, where=lambda r: r["kind"] == "k")
        assert keyboard[0]["data"][4:6] == "04"
    finally:
        fresh.close()


def test_receiver_types_a_burst_in_order(router, receiver, bound_s3):
    """inject text queues every press and release at once: the link must keep
    each transition, not just the latest state."""
    _wait_selected(receiver)
    text = "the quick brown fox jumps over the lazy dog"
    start = receiver.next_report()
    router.cmd(f"inject text {text}")
    time.sleep(1.5)
    keys = [bytes.fromhex(r["data"]) for r in receiver.all_reports(start) if r["kind"] == "k"]
    typed = "".join(" " if k[2] == 0x2C else chr(ord("a") + k[2] - KEY_A) for k in keys if k[2])
    assert typed == text
    assert keys[-1] == bytes(8), "ends released"


def test_ble_and_receiver_slots_switch_cleanly(router, harness, receiver, paired_s1):
    from hidrouter import flows

    flows.bind_receiver(router, receiver, 3)
    router.select(1)
    router.wait_encrypted(1, timeout=20)

    since = router.mark()
    router.select(3)
    router.wait_event("disconnected", since=since, timeout=5, where=lambda e: e.get("drop") == "slot_changed")
    _wait_selected(receiver)

    harness_start = harness.next_report()
    start = receiver.next_report()
    router.tap(KEY_A)
    receiver.wait_reports(start, 2, where=lambda r: r["kind"] == "k")
    time.sleep(0.3)
    assert not harness.reports(harness_start)["reports"], "input goes only to the active slot"


def test_receiver_latency(router, receiver, bound_s3, run_dir):
    _wait_selected(receiver)
    router.stats(reset=True)
    for _ in range(30):
        router.tap(KEY_A)
        time.sleep(0.03)
    hub = router.receivers()
    artifacts.write_json(run_dir / "receiver_latency.json", hub)
    latency = hub["input_to_radio_us"]
    slot = next(s for s in hub["slots"] if s["slot"] == 3)
    assert latency["count"] >= 30
    assert latency["mean"] < 5000, f"router-induced latency {latency}"
    assert slot["ack_mean_us"] < 5000, f"radio delivery {slot}"
    assert slot["lost"] <= 2
