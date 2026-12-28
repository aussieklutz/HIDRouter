"""Fixtures for the hardware journeys: one router, one harness board and,
for tests/hw/test_receivers.py, one USB receiver plugged into this PC.

Run with:  python -m pytest tests/hw -v
Each test gets its own artifact directory with both boards' raw logs.
Boards are found by asking (`hello`), or via HIDRTR_ROUTER_PORT /
HIDRTR_HARNESS_PORT / HIDRTR_RECEIVER_PORT. Tests whose boards are missing
are skipped.
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

from hidrouter import Harness, Receiver, Router, artifacts, discover, flows  # noqa: E402


def _port(role: str) -> str:
    try:
        return discover.find(role)
    except RuntimeError as exc:
        pytest.skip(str(exc))


@pytest.fixture(scope="session")
def router_port():
    return _port("router")


@pytest.fixture(scope="session")
def harness_port():
    return _port("harness")


@pytest.fixture(scope="session")
def receiver_port():
    return _port("receiver")


@pytest.fixture
def run_dir(request):
    return artifacts.new_run(request.node.name)


@pytest.fixture
def router(router_port, run_dir):
    device = Router(router_port, log_path=run_dir / "router.log")
    yield device
    device.close()


@pytest.fixture
def harness(harness_port, run_dir):
    device = Harness(harness_port, log_path=run_dir / "harness.log")
    yield device
    try:
        device.autoconnect(None)
    finally:
        device.close()


@pytest.fixture
def paired_s1(router, harness):
    """Slot 1 freshly paired with the harness and ready for input."""
    result = flows.pair_slot(router, harness, 1)
    flows.wait_subscribed(router)
    return result


@pytest.fixture
def receiver(receiver_port, run_dir):
    device = Receiver(receiver_port, log_path=run_dir / "receiver.log")
    yield device
    device.close()


@pytest.fixture
def bound_s3(router, receiver):
    """Slot 3 bound to the receiver and selected."""
    result = flows.bind_receiver(router, receiver, 3)
    router.select(3)
    return result
