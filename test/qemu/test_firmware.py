"""Fault scenarios with the emulated device. One sample per second."""

import json
import subprocess
import time
import tomllib

import pytest

import harness
import run
from harness import ROOT, Device, TimeServer, WireSensor, wait_until

CONFIG = "interval_s=1 delay_s=5 fault_samples=2 max_rate_c_per_min=600"


def assert_complete(bench, status):
    """Every number the device had assigned by `status` arrives, without a hole."""
    bench.received(status["readings"]["next_seq"] - 1)
    for stream, key in (("reading", "readings"), ("event", "events")):
        report = bench.report(stream)
        assert report.first == 1
        assert report.gaps == ()
        assert report.conflicts == 0
        assert report.last >= status[key]["next_seq"] - 1
        assert report.received == report.last


def test_broker_outage_with_power_cuts(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(5)

    bench.broker.stop()
    bench.device.command("sim temp 12")
    time.sleep(10)
    before = bench.report("reading").received
    held = bench.device.status()
    assert held["readings"]["pending"] >= 8
    assert held["active"] == ["high"]

    # Power cuts at arbitrary moments. The excursion goes on all the time.
    for seconds in (3.0, 1.3, 6.7):
        bench.device.kill()
        bench.device.power_on()
        bench.device.wait_line("console ready")
        time.sleep(seconds)
    held = bench.device.status()
    assert held["active"] == ["high"]
    assert held["readings"]["pending"] > 15
    assert bench.report("reading").received == before

    bench.broker.start()
    bench.device.command("sim temp 4")
    status = bench.drained()
    assert_complete(bench, status)
    changes = [(e["raised"], e["cleared"]) for e in bench.alerts()]
    assert changes.count((["high"], [])) == 1
    wait_until(
        lambda: [e["cleared"] for e in bench.alerts()].count(["high"]) == 1, "the clear event", 20
    )
    code, text = bench.receiver.run("report")
    print(text)
    assert code == 0
    assert text.count("complete") == 2


def test_broker_that_stops_answering(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(3)
    before = bench.device.status()
    bench.broker.freeze()
    # TCP stays connected. Only the missing acknowledgement shows the fault.
    wait_until(lambda: bench.device.status()["uplink"]["ack_timeouts"] >= 1, "an ack timeout", 45)
    after = bench.device.status()
    bench.broker.thaw()
    # Sampling kept its pace of one per second while communication was stuck.
    taken = after["readings"]["next_seq"] - before["readings"]["next_seq"]
    assert taken >= 0.9 * (after["up_ms"] - before["up_ms"]) / 1000 - 1
    status = bench.drained()
    assert status["uplink"]["sessions"] >= 2
    assert_complete(bench, status)


def test_receiver_restart_loses_nothing(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(3)
    bench.receiver.stop()
    time.sleep(5)
    bench.receiver.start()
    status = bench.drained()
    assert_complete(bench, status)
    # The sampler keeps its watchdog registration on the heap and nothing else.
    assert bench.device.command("sim heap") == "ok 1"


def test_records_that_the_broker_lost_are_sent_again(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(3)
    bench.receiver.stop()
    bench.device.command("sim temp 12")
    wait_until(lambda: bench.device.status()["active"] == ["high"], "the alert", 20)
    bench.drained()
    # The broker has acknowledged all of this and now forgets it.
    bench.broker.crash(lose_data=True)
    bench.broker.start()
    bench.device.wait_line("comms: connected", 60, len(bench.device.lines))
    bench.drained()

    bench.receiver.start()
    for stream in ("reading", "event"):
        wait_until(
            lambda s=stream: (r := bench.report(s)) and r.gaps and r.gaps[0].reason == "unreceived",
            f"a gap in the {stream}s",
            30,
        )
    assert bench.receiver.run("report")[0] == 1
    assert bench.alerts() == []
    # The next status confirms the gap. A restart brings it sooner.
    bench.device.kill()
    bench.device.power_on()
    bench.device.wait_line("comms: connected", 60)
    for stream in ("reading", "event"):
        wait_until(lambda s=stream: bench.report(s).gaps == (), f"the missing {stream}s", 30)
    assert_complete(bench, bench.drained())
    assert [e["raised"] for e in bench.alerts()] == [["high"]]


def test_hanging_sensor_driver_is_recovered_by_the_watchdog(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(3)
    start = len(bench.device.lines)
    bench.device.command("sim hang")
    bench.device.wait_line("task_wdt.*sampler", 45, start)
    bench.device.wait_line("console ready", 45, start)
    status = bench.drained()
    assert status["reset"] == "task_watchdog"
    bench.received(status["readings"]["next_seq"] + 2)
    assert_complete(bench, status)


@pytest.mark.parametrize("damaged", [("readings", "events"), ("nvs",)], ids=["logs", "nvs"])
def test_garbage_in_flash_does_not_stop_the_device(bench, damaged):
    for seed, partition in enumerate(damaged):
        bench.device.damage(partition, seed)
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(5)
    assert_complete(bench, bench.drained())


def test_new_limits_do_not_judge_old_readings(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(12)  # all at 4 C
    # The restart may come before the sampler has seen the new configuration.
    bench.device.command("set high_c=3.5 low_c=1 delay_s=15")
    changed_after = bench.device.status()["readings"]["next_seq"] - 1
    bench.device.command("restart", "restarting")
    wait_until(lambda: bench.alerts() != [], "the alert", 60)
    (alert,) = bench.alerts()
    assert alert["raised"] == ["high"]
    assert alert["reading"] >= changed_after + 13
    _, text = bench.receiver.run("alerts")
    assert "limits 1.0 to 3.5 C, hysteresis 0.5 C, delay 15 s" in text


def test_stuck_sensor(bench):
    bench.device.commission(bench.broker.port, CONFIG + " stuck_after_s=6")
    bench.broker.start()
    bench.receiver.start()
    bench.received(15)
    assert all(fault is None for *_, fault, _ in bench.readings())
    bench.device.command("sim fault frozen")
    wait_until(lambda: any(r[7] == "stuck" for r in bench.readings()), "the fault", 20)
    wait_until(lambda: bench.device.status()["active"] == ["sensor_fault"], "the alert", 10)
    bench.device.command("sim fault none")
    wait_until(lambda: bench.device.status()["active"] == [], "the fault to clear", 10)
    assert "temp_c" in bench.device.status()


def test_damaged_reading_is_reported_as_lost(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(5)
    bench.broker.stop()
    time.sleep(6)
    status = bench.device.status()["readings"]
    bench.device.kill()
    # Not the newest one: a damaged record at the end counts as a torn write.
    lost = status["next_seq"] - 3
    assert lost >= status["undelivered_from"]
    bench.device.flip_bit("readings", 32 * lost + 6)
    bench.device.power_on()
    bench.device.wait_line("console ready")
    bench.broker.start()
    after = bench.drained()
    assert after["readings"]["damaged"] == 1
    bench.received(after["readings"]["next_seq"] - 2)
    # One status shows the gap and the next one leads to the request. Each start
    # sends one.
    for _ in range(2):
        bench.device.kill()
        bench.device.power_on()
        bench.device.wait_line("comms: connected", 60)
        time.sleep(2)  # the status follows
    wait_until(
        lambda: (
            [(g.first, g.last, g.reason) for g in bench.report("reading").gaps]
            == [(lost, lost, "unreadable")]
        ),
        "the answer that the reading is lost",
        60,
    )
    report = bench.report("reading")
    assert report.conflicts == 0
    assert report.received == report.last - 1


def test_sensor_faults_are_reported_and_never_as_temperature(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(3)
    for command, fault in (
        ("open", "no_device"), ("short", "bus_shorted"), ("noise", "crc_mismatch"),
    ):  # fmt: skip
        bench.device.command(f"sim fault {command}")
        wait_until(lambda f=fault: any(r[7] == f for r in bench.readings()), fault, 15)
    bench.device.command("sim fault none")
    bench.device.command("sim brownout")
    wait_until(lambda: any(r[7] == "power_on_value" for r in bench.readings()), "85 C", 15)
    wait_until(lambda: bench.device.status()["active"] == [], "the fault to clear", 15)
    assert_complete(bench, bench.drained())
    for reading in bench.readings():
        temp_c, fault = reading[6:8]
        assert (temp_c is None) != (fault is None)
        assert temp_c is None or 3.9 < temp_c < 4.2
    wait_until(lambda: len(bench.alerts()) == 2, "two alert events", 10)
    assert [e["raised"] for e in bench.alerts()] == [["sensor_fault"], []]


def test_configuration_over_mqtt(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(1)
    device = bench.device.status()["device"]
    address = ["-h", "127.0.0.1", "-p", str(bench.broker.port)]

    def send(text):
        subprocess.run(
            ["mosquitto_pub", *address, "-q", "1", "-t", f"csm/{device}/config/set", "-m", text],
            check=True,
        )

    def state():
        done = subprocess.run(
            ["mosquitto_sub", *address, "-C", "1", "-W", "5", "-t", f"csm/{device}/config/state"],
            capture_output=True, text=True,
        )  # fmt: skip
        return json.loads(done.stdout)

    send("high_c=3.5 low_c=1 delay_s=0")
    wait_until(lambda: "high_c=3.500" in state()["active"], "the new limit", 10)
    wait_until(lambda: bench.device.status()["active"] == ["high"], "the alert", 10)

    send("high_c=0 low_c=5")
    wait_until(lambda: "rejected" in state(), "the refusal", 10)
    assert state()["rejected"] == "low_c must be below high_c"
    assert "high_c=3.500 low_c=1.000" in state()["active"]

    # A change on the console shows up there too.
    bench.device.command("set high_c=3.6")
    wait_until(lambda: "high_c=3.600" in state()["active"], "the limit from the console", 10)

    bench.device.kill()
    bench.device.power_on()
    bench.device.wait_line("console ready")
    assert "high_c=3.600 low_c=1.000" in bench.device.command("config", "high_c=")


def test_status_shows_the_version_of_this_release(bench):
    project = tomllib.loads((ROOT / "receiver" / "pyproject.toml").read_text())["project"]
    bench.device.power_on()
    bench.device.wait_line("console ready")
    assert bench.device.status()["version"] == project["version"]


def test_run_puts_the_current_build_into_an_existing_flash_file(tmp_path, monkeypatch):
    def build(content):
        directory = tmp_path / "qemu"
        directory.mkdir(exist_ok=True)
        for name in ("bootloader.bin", "partitions.bin", "firmware.bin"):
            (directory / name).write_bytes(content)

    started = []
    flash = tmp_path / "flash.bin"
    monkeypatch.setattr(harness, "BUILD", tmp_path)
    monkeypatch.setattr("os.execvp", lambda *command: started.append(command))
    monkeypatch.setattr("sys.argv", ["run.py", str(flash)])
    build(b"old")
    run.main()
    kept = [harness.partitions()[name][0] for name in ("nvs", "events", "readings")]
    with flash.open("r+b") as f:
        for offset in kept:
            f.seek(offset)
            f.write(b"data")
    build(b"new")
    run.main()
    image = flash.read_bytes()
    assert len(started) == 2
    assert len(image) == harness.FLASH_SIZE
    assert [image[offset : offset + 3] for offset in (0x1000, 0x8000, 0x10000)] == [b"new"] * 3
    assert [image[offset : offset + 4] for offset in kept] == [b"data"] * 3


@pytest.fixture
def time_server():
    """Started by the test when it is time. UDP port 123 needs a permission on Linux."""
    running = []

    def start():
        try:
            running.append(TimeServer())
        except OSError as error:
            pytest.skip(f"UDP port 123 is not available: {error}")

    yield start
    for server in running:
        server.close()


def test_time_of_readings(bench, time_server):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(5)
    before = bench.readings()
    assert all(r[5] is None for r in before)
    time_server()
    wait_until(lambda: "ts" in bench.device.status(), "time synchronisation", 90)
    assert_complete(bench, bench.drained())
    boot = bench.device.status()["boot"]
    now = time.time()
    dated = {r[2]: r[5] for r in bench.readings() if r[3] == boot}
    assert any(r[3] == boot for r in before)
    assert all(now - 180 < moment <= now + 1 for moment in dated.values())
    # The boot before never saw a clock, so its readings stay undated.
    assert all(r[5] is None for r in bench.readings() if r[3] != boot)

    # Boot numbers start again on an erased flash. The clock of the new log must
    # not touch the old one.
    old = bench.readings()
    (log,) = {r[1] for r in old}
    bench.device.kill()
    bench.device.erase()
    bench.device.commission(bench.broker.port, CONFIG)
    assert bench.device.status()["boot"] == boot
    wait_until(lambda: "ts" in bench.device.status(), "time synchronisation", 90)
    bench.drained()
    # The first log may have grown by what was on its way when the power went.
    after = [r for r in bench.readings() if r[1] == log]
    assert after[: len(old)] == old
    new = [r[5] for r in bench.readings() if r[1] != log and r[3] == boot]
    assert new and all(moment >= int(now) for moment in new)


def test_production_image_reads_the_sensor_and_survives_wiring_faults(tmp_path):
    """The image for real hardware, with the real 1-Wire driver.

    QEMU has no Wi-Fi, so no network is configured and readings stay in flash.
    """
    device, sensor = Device(tmp_path, "esp32"), WireSensor()
    device.attach(sensor)
    device.power_on()

    def shows(**expected):
        def match():
            status = device.status()
            return status if all(status.get(k) == v for k, v in expected.items()) else None

        return wait_until(match, str(expected), 30)

    try:
        device.wait_line("console ready")
        device.command("set interval_s=1 fault_samples=2 delay_s=0 max_rate_c_per_min=600")
        assert "sim" not in shows(temp_c=4.0, active=[])
        sensor.celsius = -3.5
        shows(temp_c=-3.5, active=["low"])
        sensor.celsius = 4.5
        shows(temp_c=4.5, active=[])

        sensor.connected = False
        assert "temp_c" not in shows(fault="no_device", active=["sensor_fault"])
        sensor.connected = True
        shows(temp_c=4.5, active=[])

        sensor.line_low = True
        assert "temp_c" not in shows(fault="bus_shorted", active=["sensor_fault"])
        sensor.line_low = False
        status = shows(temp_c=4.5, active=[])
        assert status["boot"] == 1
        # Two configurations, three alerts raised and three cleared.
        assert status["events"]["pending"] == 8
    finally:
        device.kill()
        sensor.close()


def test_crash_in_the_network_start_does_not_stop_sampling(tmp_path):
    """QEMU has no radio, so the Wi-Fi driver aborts as soon as it is started."""
    device, sensor = Device(tmp_path, "esp32"), WireSensor()
    device.attach(sensor)
    device.power_on()
    try:
        device.wait_line("console ready")
        device.command("set interval_s=1")
        device.command("wifi somewhere secret")
        device.command("restart", "restarting")
        device.wait_line("3 crashes in a row, network starts in 600 s", 60)
        first = device.status()
        assert first["reset"] == "panic"
        wait_until(
            lambda: device.status()["readings"]["next_seq"] >= first["readings"]["next_seq"] + 5,
            "five more readings",
            20,
        )
        assert device.status()["boot"] == first["boot"]
    finally:
        device.kill()
        sensor.close()
