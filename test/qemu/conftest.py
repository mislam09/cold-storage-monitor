import os
from types import SimpleNamespace

import pytest

from csm_receiver.store import Store
from harness import Broker, Device, Receiver, wait_until


@pytest.fixture
def port(worker_id):
    base = int(os.environ.get("CSM_TEST_PORT", "18510"))
    return base + int(worker_id.removeprefix("gw") or 0) if worker_id != "master" else base


@pytest.fixture
def bench(tmp_path, port):
    """A blank device, a broker that is not running yet, and a receiver."""
    device, broker, receiver = (
        Device(tmp_path), Broker(tmp_path, port), Receiver(tmp_path, port),
    )  # fmt: skip

    def log_report(stream):
        store = Store(receiver.db)
        try:
            return next((r for r in store.report() if r.stream == stream), None)
        finally:
            store.close()

    def received(count):
        wait_until(
            lambda: (r := log_report("reading")) and r.received >= count,
            f"{count} readings at the receiver",
            60,
        )

    def alerts():
        store = Store(receiver.db)
        try:
            return [event for _, _, event in store.events("alert")]
        finally:
            store.close()

    def readings():
        store = Store(receiver.db)
        try:
            return list(store.readings())
        finally:
            store.close()

    def drained():
        """Waits until the device has nothing left to deliver. Returns its status."""

        def empty():
            s = device.status()
            return s if s["readings"]["pending"] <= 1 and s["events"]["pending"] == 0 else None

        return wait_until(empty, "an empty device buffer", 90)

    yield SimpleNamespace(
        device=device, broker=broker, receiver=receiver, report=log_report, received=received,
        alerts=alerts, readings=readings, drained=drained,
    )  # fmt: skip
    device.kill()
    receiver.stop()
    broker.stop()
