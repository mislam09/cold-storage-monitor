"""Random faults for some minutes, then a check that nothing was lost.

    uv run --project receiver test/qemu/soak.py [--minutes 5] [--seed 1] [--port 18519]

Cuts the device's power, kills and restarts the broker, and changes temperature,
sensor and alert limits at random. Half of the time a killed broker also loses its data. Exit status
1 if a number is missing at the end, a record was altered, or an alert was raised or
cleared twice in a row.
"""

import argparse
import random
import re
import sys
import tempfile
import time
from pathlib import Path

from csm_receiver.store import LogReport, Store
from harness import Broker, Device, Receiver, wait_until

COMMANDS = (
    "sim temp 12", "sim temp 4", "sim temp -3", "sim fault open", "sim fault none",
    "set delay_s=5 high_c=8", "set delay_s=2 high_c=3.5",
)  # fmt: skip


def disturb(device: Device, broker: Broker, rng: random.Random, seconds: float) -> None:
    device_restarts = broker_crashes = 0
    broker_up = True
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        time.sleep(rng.uniform(0.5, 9))
        action = rng.choices(("power", "broker", "command"), (5, 3, 3))[0]
        if action == "power":
            device.kill()
            device.power_on()
            device_restarts += 1
        elif action == "command":
            device.wait_line("console ready")
            device.command(rng.choice(COMMANDS))
        elif broker_up:
            broker.crash(lose_data=rng.random() < 0.5)
            broker_up = False
            broker_crashes += 1
        else:
            broker.start()
            broker_up = True
    if not broker_up:
        broker.start()
    print(f"{device_restarts} power cuts, {broker_crashes} broker crashes")


def requested_again(receiver_log: str) -> set[tuple[str, int]]:
    return {
        (stream, number)
        for stream, ranges in re.findall(r"asking again for (\w+) ([-0-9 ]+)", receiver_log)
        for first, last in (r.split("-") for r in ranges.split())
        for number in range(int(first), int(last) + 1)
    }


def is_complete(report: LogReport, next_seq: dict[str, int]) -> bool:
    return report.first == 1 and not report.gaps and report.last >= next_seq[report.stream] - 1


def caught_up(database: Path, next_seq: dict[str, int]) -> bool:
    store = Store(database)
    try:
        return all(is_complete(r, next_seq) for r in store.report())
    finally:
        store.close()


def check(database: Path, next_seq: dict[str, int]) -> bool:
    store = Store(database)
    good = True
    for r in store.report():
        complete = is_complete(r, next_seq)
        good = good and complete and r.conflicts == 0
        print(
            f"{r.stream}s: {r.received} received, {r.duplicates} duplicates, "
            f"{r.conflicts} altered, {'complete' if complete else f'missing {r.gaps}'}"
        )
    active, alternating = set(), True
    alerts = sorted((event for _, _, event in store.events("alert")), key=lambda e: e["seq"])
    for event in alerts:
        raised, cleared = set(event["raised"]), set(event["cleared"])
        alternating = alternating and not raised & active and cleared <= active
        active = active - cleared | raised
    order = "each raised and cleared in turn" if alternating else "OUT OF ORDER"
    print(f"{len(alerts)} alert events, {order}")
    store.close()
    return good and alternating


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--minutes", type=float, default=5)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--port", type=int, default=18519)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory() as name:
        directory = Path(name)
        device, broker = Device(directory), Broker(directory, args.port)
        receiver = Receiver(directory, args.port)
        try:
            device.commission(
                args.port, "interval_s=1 delay_s=5 fault_samples=2 max_rate_c_per_min=600"
            )
            broker.start()
            receiver.start()
            disturb(device, broker, random.Random(args.seed), args.minutes * 60)

            device.kill()
            device.power_on()
            device.wait_line("console ready")

            def drained():
                s = device.status()
                return s if s["readings"]["pending"] <= 1 and s["events"]["pending"] == 0 else None

            status = wait_until(drained, "an empty device buffer", 120)
            next_seq = {
                "reading": status["readings"]["next_seq"],
                "event": status["events"]["next_seq"],
            }
            # The receiver reconnects within 30 s. What the broker lost is requested
            # after the second status message.
            wait_until(lambda: caught_up(receiver.db, next_seq), "the last records", 240)
        finally:
            device.kill()
            receiver.stop()
            broker.stop()
        requested = requested_again((directory / "receiver.log").read_text())
        print(f"{len(requested)} records requested again after the broker lost them")
        return 0 if check(receiver.db, next_seq) else 1


if __name__ == "__main__":
    sys.exit(main())
