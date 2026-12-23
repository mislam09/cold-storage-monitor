"""Fault scenarios with the emulated device. One sample per second."""

import json
import subprocess
import time

import pytest

from harness import Device, TimeServer, WireSensor, wait_until

CONFIG = "interval_s=1 delay_s=5 fault_samples=2 max_rate_c_per_min=600"


def assert_complete(bench, status):
    """Every number the device had assigned by `status` arrives, without a hole."""
    bench.received(status["readings"]["next_seq"] - 1)
    for stream, key in (("reading", "readings"), ("event", "events")):
        report = bench.report(stream)
        if report is None:
            assert status[key]["next_seq"] == 1
            continue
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
        bench.device.wait_line("Returned from app_main")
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
    bench.device.wait_line("Returned from app_main", 45, start)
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

    bench.device.kill()
    bench.device.power_on()
    bench.device.wait_line("Returned from app_main")
    assert "high_c=3.500 low_c=1.000" in bench.device.command("config", "high_c=")


def test_readings_before_time_sync_are_dated_later(bench):
    bench.device.commission(bench.broker.port, CONFIG)
    bench.broker.start()
    bench.receiver.start()
    bench.received(5)
    before = bench.readings()
    assert all(r[5] is None for r in before)
    try:
        server = TimeServer()
    except OSError as error:
        pytest.skip(f"UDP port 123 is not available: {error}")
    try:
        wait_until(lambda: "ts" in bench.device.status(), "time synchronisation", 90)
        assert_complete(bench, bench.drained())
    finally:
        server.close()
    boot = bench.device.status()["boot"]
    now = time.time()
    dated = {r[2]: r[5] for r in bench.readings() if r[3] == boot}
    assert any(r[3] == boot for r in before)
    assert all(now - 180 < moment <= now + 1 for moment in dated.values())
    # The boot before never saw a clock, so its readings stay undated.
    assert all(r[5] is None for r in bench.readings() if r[3] != boot)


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
        device.wait_line("Returned from app_main")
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
        assert status["events"]["pending"] == 6
    finally:
        device.kill()
        sensor.close()
