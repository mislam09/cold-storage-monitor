"""Prints stack, heap and backlog figures from one run in QEMU.

Run from the repository root:
    uv run --project receiver test/qemu/measure.py
"""

import tempfile
import time
from pathlib import Path

from harness import Broker, Device, Receiver, wait_until

PORT = 18519
BACKLOG_SECONDS = 30


def main() -> None:
    with tempfile.TemporaryDirectory() as name:
        directory = Path(name)
        device, broker = Device(directory), Broker(directory, PORT)
        receiver = Receiver(directory, PORT)
        try:
            device.commission(PORT, "interval_s=1 delay_s=5 fault_samples=2 max_rate_c_per_min=600")
            time.sleep(BACKLOG_SECONDS)
            device.kill()
            broker.start()
            receiver.start()
            device.power_on()  # connects at once instead of after a long backoff
            device.wait_line("comms: connected", 60)
            waiting = int(device.wait_line("readings waiting").split(", ")[1].split()[0])
            start = time.monotonic()
            wait_until(lambda: device.status()["readings"]["pending"] <= 1, "delivery", 60)
            seconds = time.monotonic() - start
            # Exercise the rarer paths too, so that they count in the stack marks.
            for command in ("sim temp 12", "sim fault noise", "sim fault none", "sim temp 4"):
                device.command(command)
                time.sleep(4)
            device.command("set delay_s=6")
            time.sleep(2)
            status = device.status()
        finally:
            device.kill()
            receiver.stop()
            broker.stop()

    capacity = status["readings"]["capacity"]
    print(f"buffer: {capacity} readings, {capacity / 60:.0f} h at one per minute")
    print(f"backlog: {waiting} readings delivered in {seconds:.1f} s")
    print(f"smallest free stack in bytes: {status['stack_free']}")
    print(f"heap: {status['heap_free']} bytes free, {status['heap_min_free']} at the lowest")


if __name__ == "__main__":
    main()
