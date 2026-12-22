"""Human-in-the-loop validation with the real USB keyboard and mouse.

For each area (default: the top surface only) the operator presses a key and
then clicks and moves the mouse. Each step checks three independent pieces of
evidence instead of inferring one from another:

1. USB ingress  - the router's per-interface report counters went up
2. BLE egress   - the router's notify counter went up
3. Host receipt - the harness received input reports

Preconditions are checked up front: hub support compiled in, at least one
keyboard and one mouse interface attached, and an encrypted, subscribed link.
"""

from __future__ import annotations

from typing import Dict, List

from . import artifacts
from .devices import Harness, Router


def _usb_reports(router: Router) -> Dict[int, int]:
    return {i["source"]: i["reports"] for i in router.cmd("usb")["interfaces"]}


def _prompt(text: str) -> None:
    input(f"{text}\n  press Enter when done... ")


def run_guided(areas: List[str]) -> int:
    run = artifacts.new_run("guided")
    results = []
    with Router(log_path=run / "router.log") as router, Harness(log_path=run / "harness.log") as harness:
        state = router.state()
        problems = []
        if not state["usb"]["hub_support"]:
            problems.append("firmware built without USB hub support")
        if state["usb"]["keyboards"] < 1:
            problems.append("no USB keyboard interface attached to the router")
        if state["usb"]["mice"] < 1:
            problems.append("no USB mouse interface attached to the router")
        conn = state["conn"]
        if not (conn.get("up") and conn.get("encrypted")):
            problems.append("router is not connected to the harness; run `python -m hidrouter pair N` first")
        if problems:
            for p in problems:
                print(f"[blocked] {p}")
            artifacts.write_json(run / "summary.json", {"result": "blocked", "problems": problems, "state": state})
            return 2

        for area in areas:
            for kind, instruction in (
                ("keyboard", "press and release one letter key"),
                ("mouse", "click the left button once and move the mouse a little"),
            ):
                usb_before = _usb_reports(router)
                notifies_before = router.stats()["notifies"]
                harness_before = harness.next_report()
                _prompt(f"\n[{area} / {kind}] Using the {area} area, {instruction}.")
                usb_after = _usb_reports(router)
                notifies_after = router.stats()["notifies"]
                received = harness.reports(harness_before)["reports"]
                usb_delta = sum(usb_after.get(k, 0) - usb_before.get(k, 0) for k in usb_after)
                matching = [r for r in received if r["usage"].lower().startswith(kind[:5])]
                checks = {
                    "usb_ingress": usb_delta > 0,
                    "ble_egress": notifies_after > notifies_before,
                    "host_receipt": len(matching) > 0,
                }
                ok = all(checks.values())
                print(f"[{'PASS' if ok else 'FAIL'}] {area} {kind}: " +
                      ", ".join(f"{k}={'yes' if v else 'NO'}" for k, v in checks.items()))
                results.append({"area": area, "kind": kind, "checks": checks, "reports": received[:20]})

        summary = {
            "result": "passed" if all(all(r["checks"].values()) for r in results) else "failed",
            "results": results,
            "stats": router.stats(),
        }
        artifacts.write_json(run / "summary.json", summary)
        print(f"\nartifacts: {run}")
        return 0 if summary["result"] == "passed" else 1
