"""Runs the real firmware image in Espressif's QEMU against a real MQTT broker."""

import json
import os
import random
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from collections.abc import Callable
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / ".pio" / "build"
FLASH_SIZE = 4 * 1024 * 1024
QEMU = os.environ.get("CSM_QEMU", "qemu-system-xtensa")
MOSQUITTO = shutil.which("mosquitto") or "/usr/sbin/mosquitto"
# Address of the host as seen from QEMU's user-mode network.
HOST = "10.0.2.2"


def partitions() -> dict[str, tuple[int, int]]:
    """Name -> (offset, size) from the partition table that is built into the image."""
    out = {}
    for line in (ROOT / "partitions.csv").read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            name, _, _, offset, size = [field.strip() for field in line.split(",")]
            out[name] = (int(offset, 0), int(size, 0))
    return out


def wait_until(condition: Callable, what: str, timeout: float):
    """Returns the first true value of `condition`, or fails after `timeout` seconds."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if value := condition():
            return value
        time.sleep(0.1)
    raise AssertionError(f"timed out after {timeout:.0f} s waiting for {what}")


def create_flash(path: Path, environment: str) -> None:
    """Writes the flash image of a factory-new device."""
    path.write_bytes(b"\xff" * FLASH_SIZE)
    upload(path, environment)


def upload(path: Path, environment: str) -> None:
    """Replaces the firmware. Settings and logs stay, as after a real upload."""
    with path.open("r+b") as f:
        for offset, name in (
            (0x1000, "bootloader.bin"),
            (0x8000, "partitions.bin"),
            (0x10000, "firmware.bin"),
        ):
            f.seek(offset)
            f.write((BUILD / environment / name).read_bytes())


def qemu_command(flash: Path) -> list[str]:
    return [QEMU, "-machine", "esp32", "-m", "4M", "-display", "none", "-monitor", "none",
            "-serial", "stdio", "-drive", f"file={flash},if=mtd,format=raw",
            "-nic", "user,model=open_eth"]  # fmt: skip


class Device:
    """One ESP32. The flash file is what survives kill()."""

    def __init__(self, directory: Path, environment: str = "qemu") -> None:
        self.flash = directory / "flash.bin"
        self._environment = environment
        self.log = (directory / "serial.log").open("ab")
        self.lines: list[str] = []
        self._process: subprocess.Popen | None = None
        self._wiring: list[str] = []
        create_flash(self.flash, environment)

    def damage(self, partition: str, seed: int) -> None:
        """Overwrites a partition with random bytes."""
        offset, size = partitions()[partition]
        with self.flash.open("r+b") as f:
            f.seek(offset)
            f.write(random.Random(seed).randbytes(size))

    def flip_bit(self, partition: str, position: int) -> None:
        offset, _ = partitions()[partition]
        with self.flash.open("r+b") as f:
            f.seek(offset + position)
            byte = f.read(1)[0]
            f.seek(offset + position)
            f.write(bytes([byte ^ 1]))

    def erase(self) -> None:
        """Back to a factory-new device. The device identity is not in the flash."""
        create_flash(self.flash, self._environment)

    def attach(self, sensor: "WireSensor") -> None:
        """Connects a sensor to UART1, the 1-Wire bus of the production image."""
        self._wiring = ["-chardev", f"socket,id=wire,host=127.0.0.1,port={sensor.port}",
                        "-serial", "chardev:wire"]  # fmt: skip

    def power_on(self) -> None:
        assert self._process is None
        self.lines = []
        self._process = subprocess.Popen(
            qemu_command(self.flash) + self._wiring,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        threading.Thread(target=self._read, args=(self._process, self.lines), daemon=True).start()

    def _read(self, process: subprocess.Popen, lines: list[str]) -> None:
        for raw in process.stdout:
            self.log.write(raw)
            self.log.flush()
            lines.append(raw.decode(errors="replace").rstrip())

    def kill(self) -> None:
        """Power cut: SIGKILL, no chance for the firmware or QEMU to finish anything."""
        if self._process is not None:
            self._process.kill()
            self._process.wait()
            self._process = None

    def wait_line(self, pattern: str, timeout: float = 30, start: int = 0) -> str:
        def match():
            return next((line for line in self.lines[start:] if re.search(pattern, line)), None)

        return wait_until(match, f"serial output matching {pattern!r}", timeout)

    def command(self, text: str, reply: str = "^ok") -> str:
        start = len(self.lines)
        self._process.stdin.write(text.encode() + b"\n")
        self._process.stdin.flush()
        return self.wait_line(reply, 15, start)

    def status(self) -> dict:
        return json.loads(self.command("status", r'^\{"device"'))

    def commission(self, port: int, config: str) -> None:
        """First start of a blank device, up to the restart that applies the settings."""
        self.power_on()
        self.wait_line("console ready")
        self.command(f"broker mqtt://{HOST}:{port}")
        self.command(f"ntp {HOST}")
        self.command(f"set {config}")
        start = len(self.lines)
        self.command("restart", "restarting")
        self.wait_line("console ready", start=start)


class Broker:
    """mosquitto with the settings that this project recommends."""

    def __init__(self, directory: Path, port: int) -> None:
        self.port = port
        self._directory = directory
        self._config = directory / "mosquitto.conf"
        recommended = (ROOT / "receiver" / "mosquitto.conf").read_text()
        self._config.write_text(recommended.replace("listener 1883", f"listener {port}"))
        self._log = (directory / "mosquitto.log").open("ab")
        self._process: subprocess.Popen | None = None

    def start(self) -> None:
        self._process = subprocess.Popen(
            [MOSQUITTO, "-c", self._config],
            cwd=self._directory,
            stdout=self._log,
            stderr=self._log,
        )

        def listening():
            with socket.socket() as s:
                return s.connect_ex(("127.0.0.1", self.port)) == 0

        wait_until(listening, "mosquitto", 10)

    def stop(self) -> None:
        if self._process is not None:
            self._process.send_signal(signal.SIGCONT)
            self._process.terminate()
            self._process.wait(10)
            self._process = None

    def crash(self, lose_data: bool = False) -> None:
        self._process.kill()
        self._process.wait()
        self._process = None
        if lose_data:
            (self._directory / "mosquitto.db").unlink(missing_ok=True)

    def freeze(self) -> None:
        """Connections stay open, but nothing is answered any more."""
        self._process.send_signal(signal.SIGSTOP)

    def thaw(self) -> None:
        self._process.send_signal(signal.SIGCONT)


class Receiver:
    """The csm-receiver command line tool, run the way a user runs it."""

    def __init__(self, directory: Path, port: int) -> None:
        self.db = directory / "readings.db"
        self._port = port
        self._log = (directory / "receiver.log").open("ab")
        self._process: subprocess.Popen | None = None

    def start(self) -> None:
        self._process = subprocess.Popen(
            [sys.executable, "-m", "csm_receiver", "collect", "--db", self.db,
             "--broker", f"127.0.0.1:{self._port}"],
            stdout=self._log, stderr=self._log,
        )  # fmt: skip
        wait_until(self.db.exists, "the database", 10)

    def stop(self) -> None:
        if self._process is not None:
            self._process.terminate()
            self._process.wait(10)
            self._process = None

    def run(self, command: str) -> tuple[int, str]:
        done = subprocess.run(
            [sys.executable, "-m", "csm_receiver", command, "--db", self.db],
            capture_output=True, text=True,
        )  # fmt: skip
        return done.returncode, done.stdout


class WireSensor:
    """A DS18B20 seen from the UART that generates the time slots.

    Every UART byte is one slot. The bus is open-drain, so the byte that comes
    back is the byte that was sent, with some bits pulled low by the sensor.
    """

    RESET, SLOT_1, SLOT_0 = 0xF0, 0xFF, 0x00

    def __init__(self) -> None:
        self.celsius = 4.0
        self.connected = True
        self.line_low = False
        self._scratchpad = self._encode(85.0)
        self._listener = socket.create_server(("127.0.0.1", 0))
        self.port = self._listener.getsockname()[1]
        threading.Thread(target=self._serve, daemon=True).start()

    def close(self) -> None:
        self._listener.close()

    @staticmethod
    def _encode(celsius: float) -> bytes:
        pad = struct.pack("<h", round(celsius * 16)) + bytes([0x4B, 0x46, 0x7F, 0xFF, 0x0C, 0x10])
        crc = 0
        for byte in pad:
            crc ^= byte
            for _ in range(8):
                crc = crc >> 1 ^ (0x8C if crc & 1 else 0)
        return pad + bytes([crc])

    def _serve(self) -> None:
        connection, _ = self._listener.accept()
        connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        command: list[int] = []
        answer: list[int] = []
        while data := connection.recv(1):
            sent = data[0]
            if self.line_low:
                continue  # no edges, so the receiver sees nothing at all
            back = sent
            if sent == self.RESET:
                command, answer = [], []
                back = 0xE0 if self.connected else sent
            elif self.connected and answer:
                back = self.SLOT_1 if answer.pop(0) else 0xFC
            elif self.connected:
                command.append(1 if sent == self.SLOT_1 else 0)
                if len(command) == 16:
                    answer = self._execute(command)
            connection.sendall(bytes([back]))

    def _execute(self, bits: list[int]) -> list[int]:
        skip_rom, function = (sum(b << i for i, b in enumerate(bits[n : n + 8])) for n in (0, 8))
        if skip_rom != 0xCC:
            return []
        if function == 0x44:
            self._scratchpad = self._encode(self.celsius)
        if function != 0xBE:
            return []
        return [byte >> i & 1 for byte in self._scratchpad for i in range(8)]


class TimeServer:
    """Minimal SNTP server on UDP port 123, the only port lwIP asks."""

    NTP_TO_UNIX = 2208988800

    def __init__(self) -> None:
        self._socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._socket.bind(("0.0.0.0", 123))
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self) -> None:
        while True:
            try:
                request, peer = self._socket.recvfrom(256)
            except OSError:
                return
            now = time.time() + self.NTP_TO_UNIX
            stamp = struct.pack("!II", int(now), int(now % 1 * 2**32))
            header = struct.pack("!BBbbIII", 0x24, 1, 6, -20, 0, 0, 0x4C4F434C)
            self._socket.sendto(header + stamp + request[40:48] + stamp + stamp, peer)

    def close(self) -> None:
        self._socket.close()
