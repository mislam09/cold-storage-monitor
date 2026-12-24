"""Runs the simulation build in this terminal, with the firmware's console on it.

    uv run --project receiver test/qemu/run.py [flash file]

The flash file is created if it does not exist and keeps readings and settings
between runs. The firmware in it is replaced by the current build. Inside the
emulator, 10.0.2.2 is this machine. Ctrl-C cuts the power.
"""

import os
import sys
from pathlib import Path

from harness import create_flash, qemu_command, upload


def main() -> None:
    flash = Path(sys.argv[1] if len(sys.argv) > 1 else "flash.bin")
    if flash.exists():
        upload(flash, "qemu")
    else:
        create_flash(flash, "qemu")
    command = qemu_command(flash)
    os.execvp(command[0], command)


if __name__ == "__main__":
    main()
