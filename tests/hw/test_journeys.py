"""End-to-end journeys on real hardware.

References like (A3) point at docs/ble-pairing-edge-cases.md.
"""

from __future__ import annotations

import time

import pytest

from hidrouter import SLOT_NAMES, flows, wait_until

KEY_A = 0x04


def _keyboard_reports(reports):
    return [r for r in reports if r["usage"].upper().startswith("KEYBOARD")]


def _mouse_reports(reports):
    return [r for r in reports if r["usage"].upper().startswith("MOUSE")]


def test_boot_state_is_coherent(router):
    state = router.state()
    assert state["usb"]["hub_support"], "hub support missing from the build (lesson 5)"
    addresses = [s["address"] for s in state["slots"]]
    assert len(set(addresses)) == 6, "every slot needs its own identity address (A1)"
    for slot in state["slots"]:
        first = int(slot["address"][:2], 16)
        assert first & 0xC0 == 0xC0, "static random address must have top bits 11 (A2)"
    assert [s["name"] for s in state["slots"]] == SLOT_NAMES


def test_pair_then_type_and_click(router, harness, paired_s1):
    state = router.state()
    assert state["slots"][0]["paired"]
    assert state["conn"]["encrypted"] and state["conn"]["authenticated"], "KeyboardOnly pairing gives MITM (B1)"

    start = harness.next_report()
    router.tap(KEY_A)
    reports = harness.wait_reports(start, 2)
    keyboard = _keyboard_reports(reports)
    assert keyboard[0]["data"][4:6] == "04", "key press reaches the host"
    assert keyboard[-1]["data"] == "00" * 8, "release reaches the host (stuck-key regression)"

    start = harness.next_report()
    router.cmd("inject click 1")
    mouse = _mouse_reports(harness.wait_reports(start, 2))
    assert mouse[0]["data"].startswith("01") and mouse[-1]["data"].startswith("00")


def test_occupied_slot_is_not_discoverable(router, harness, paired_s1):
    harness.disconnect()
    time.sleep(1.0)
    seen = harness.find(SLOT_NAMES[0])
    assert seen is not None, "paired slot keeps advertising for reconnects"
    assert not seen["discoverable"], "reconnect advertising must not be discoverable (B5)"


def test_reconnect_restores_subscriptions(router, harness, paired_s1):
    peer = paired_s1["slot"]["address"]
    since = router.mark()
    harness.disconnect()
    router.wait_event("disconnected", since=since, timeout=10)
    harness.autoconnect(peer)
    router.wait_encrypted(1, timeout=30)
    # No re-subscription by the host: CCCDs come back from the slot store (C1).
    flows.wait_subscribed(router, timeout=10)
    start = harness.next_report()
    router.tap(KEY_A)
    assert _keyboard_reports(harness.wait_reports(start, 2))


def test_slot_switch_releases_old_host_then_switches(router, harness, paired_s1):
    start = harness.next_report()
    router.cmd(f"inject keys 0x02 {KEY_A:#x}")  # hold Shift+A
    harness.wait_reports(start, 1)
    since = router.mark()
    released_from = harness.next_report()
    router.select(2)
    router.wait_event("releasing", since=since, timeout=5)
    router.wait_event("disconnected", since=since, timeout=10)
    identity = router.wait_event("identity", since=since, timeout=10)
    assert identity["slot"] == 2
    final = _keyboard_reports(harness.reports(released_from)["reports"])
    assert final and final[-1]["data"] == "00" * 8, "old host sees everything released (D3)"
    router.cmd("inject release")


def test_held_keys_are_masked_after_switch_back(router, harness, paired_s1):
    flows.pair_slot(router, harness, 2)
    flows.wait_subscribed(router)
    router.cmd(f"inject keys 0 {KEY_A:#x}")  # holding 'a' while switching
    since = router.mark()
    router.select(1)
    router.wait_event("identity", since=since, timeout=10, where=lambda e: e["slot"] == 1)
    harness.autoconnect(paired_s1["slot"]["address"])
    router.wait_encrypted(1, timeout=30)
    flows.wait_subscribed(router)
    start = harness.next_report()
    router.cmd(f"inject keys 0 {KEY_A:#x}")  # still held: must stay masked (D4)
    time.sleep(0.5)
    leaked = [r for r in _keyboard_reports(harness.reports(start)["reports"]) if "04" in r["data"][4:]]
    assert not leaked
    router.cmd("inject release")


def test_clear_rotates_identity_address(router, harness, paired_s1):
    old = router.slot(1)["address"]
    since = router.mark()
    router.clear(1)
    cleared = router.wait_event("slot_cleared", since=since, timeout=15)
    assert cleared["new_address"] != old, "clearing must rotate the address (A3)"
    state = router.state()
    assert not state["slots"][0]["paired"]
    assert state["link"]["phase"] in ("idle", "cooldown")


def test_foreign_host_cannot_pair_occupied_slot(router, harness, paired_s1):
    address = paired_s1["slot"]["address"]
    harness.disconnect()
    harness.unbond_all()  # harness forgets; router still holds the bond
    since = router.mark()
    with pytest.raises(Exception):
        harness.connect(address, timeout_s=20)
    assert router.slot(1)["paired"], "existing bond untouched (B5/B6)"
    events = [e["evt"] for e in router.link.events(since_host_time=since)]
    assert "bond_stored" not in events


def test_reboot_keeps_bond_and_reconnects(router, harness, paired_s1):
    address = paired_s1["slot"]["address"]
    harness.autoconnect(address)
    router.reboot()
    state = router.state()
    assert state["slots"][0]["paired"] and state["slots"][0]["address"] == address
    router.wait_encrypted(1, timeout=40)
    flows.wait_subscribed(router)
    start = harness.next_report()
    router.tap(KEY_A)
    assert _keyboard_reports(harness.wait_reports(start, 2))


def test_led_output_reaches_router(router, harness, paired_s1):
    since = router.mark()
    harness.cmd("led 0x02")
    event = router.wait_event("led_output", since=since, timeout=5)
    assert event["leds"] == 2
    assert router.slot(1)["leds"] == 2


def test_keyboard_latency_is_bounded(router, harness, paired_s1):
    router.stats(reset=True)
    start = harness.next_report()
    for _ in range(50):
        router.tap(KEY_A)
    reports = harness.wait_reports(start, 100, timeout=15)
    assert len(_keyboard_reports(reports)) >= 100, "every press and release delivered in order"
    latency = router.stats()["latency_us"]["keyboard"]
    assert latency["count"] >= 100
    assert latency["max"] < 60_000, f"router-internal keyboard latency too high: {latency}"


def test_mouse_motion_drains_at_60hz(router, harness, paired_s1):
    router.stats(reset=True)
    start = harness.next_report()
    begin = time.monotonic()
    total = 0
    while time.monotonic() - begin < 1.0:
        router.move(3, 0)
        total += 3
    reports = _mouse_reports(harness.wait_reports(start, 30, timeout=5))
    time.sleep(0.3)
    reports = _mouse_reports(harness.reports(start)["reports"])
    xs = [int.from_bytes(bytes.fromhex(r["data"][2:6]), "little", signed=True) for r in reports]
    assert sum(xs) == total, "accumulated motion is never lost"
    span = (reports[-1]["t_us"] - reports[0]["t_us"]) / 1e6
    assert len(reports) / max(span, 0.001) >= 55, "moving motion reaches the host at ~60 Hz or better"


def test_pairing_window_expires_without_host(router, harness):
    router.cmd("config settle_ms 500")
    router.select(3)
    router.clear(3)
    since = router.mark()
    router.pair("none")
    opened = router.wait_event("pairing_window_open", since=since, timeout=5)
    assert opened["slot"] == 3
    router.cmd("cancel")
    router.wait_event("pairing_window_closed", since=since, timeout=5)
    wait_until(lambda: router.state()["link"]["phase"] == "idle", 10, what="idle after cancelling")
