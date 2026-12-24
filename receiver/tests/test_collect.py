import argparse
import json
import logging
import socket

import pytest

from csm_receiver.cli import _broker
from csm_receiver.collect import Collector
from csm_receiver.store import Store

DEVICE = "csm-1"


class RecordingClient:
    def __init__(self):
        self.published = []

    def publish(self, topic, payload, qos):
        self.published.append((topic, payload, qos))


@pytest.fixture
def collector(tmp_path):
    collector = Collector(Store(tmp_path / "readings.db"), "test")
    collector.client = RecordingClient()
    return collector


def receive(collector, *numbers):
    for seq in numbers:
        body = {"log": "aa", "seq": seq, "boot": 1, "up_ms": seq * 1000, "temp_c": 4.0}
        collector._handle(f"csm/{DEVICE}/reading", json.dumps(body).encode())


def status(collector, *, following, undelivered_from, oldest=1):
    readings = {"oldest_seq": oldest, "next_seq": following, "undelivered_from": undelivered_from}
    events = {"log": "ee", "oldest_seq": 1, "next_seq": 1, "undelivered_from": 1}
    body = {"readings": {"log": "aa", **readings}, "events": events}
    collector._handle(f"csm/{DEVICE}/status", json.dumps(body).encode())


def test_asks_again_only_if_a_gap_stays(collector):
    receive(collector, 1, 2, 6)
    status(collector, following=9, undelivered_from=9)
    assert collector.client.published == []  # the broker may still be sending them
    status(collector, following=9, undelivered_from=9)
    assert collector.client.published == [(f"csm/{DEVICE}/resend", "reading aa 3-5 7-8", 1)]


def test_several_gaps_are_requested_together(collector):
    receive(collector, *range(1, 30, 2))
    for _ in range(2):
        status(collector, following=30, undelivered_from=30)
    wanted = " ".join(f"{n}-{n}" for n in range(2, 18, 2))
    assert [p[1] for p in collector.client.published] == [f"reading aa {wanted}"]


def test_a_new_gap_is_not_requested_with_an_old_one(collector):
    receive(collector, 1, 3)
    status(collector, following=4, undelivered_from=4)
    receive(collector, 6)
    status(collector, following=7, undelivered_from=7)
    assert [p[1] for p in collector.client.published] == ["reading aa 2-2"]


def test_does_not_ask_while_the_gap_is_closing(collector):
    receive(collector, 1, 9)
    status(collector, following=10, undelivered_from=10)
    receive(collector, 2, 3)
    status(collector, following=10, undelivered_from=10)
    receive(collector, 4, 5, 6, 7, 8)
    status(collector, following=10, undelivered_from=10)
    assert collector.client.published == []


def test_does_not_ask_for_what_the_device_cannot_or_will_still_send(collector):
    receive(collector, 1, 5, 9)
    for _ in range(3):
        status(collector, oldest=5, following=10, undelivered_from=6)
    assert collector.client.published == []


def test_new_receiver_asks_for_everything_the_device_holds(collector):
    for _ in range(2):
        status(collector, oldest=128, following=500, undelivered_from=500)
    assert [p[1] for p in collector.client.published] == ["reading aa 128-499"]


def test_readings_lost_at_the_end_are_requested(collector):
    receive(collector, 1)
    for _ in range(2):
        status(collector, following=5, undelivered_from=5)
    assert [p[1] for p in collector.client.published] == ["reading aa 2-4"]


def test_an_unanswered_request_does_not_hold_up_the_others(collector):
    receive(collector, *range(1, 30, 2))
    for _ in range(4):
        status(collector, following=30, undelivered_from=30)
    asked = [p[1].removeprefix("reading aa ").split() for p in collector.client.published]
    assert [len(ranges) for ranges in asked] == [8, 8, 8]
    assert {r for ranges in asked[:2] for r in ranges} == {f"{n}-{n}" for n in range(2, 30, 2)}


def test_does_not_ask_again_for_what_the_device_cannot_read(collector):
    receive(collector, 1, 9)
    answer = {"stream": "reading", "log": "aa", "first": 2, "last": 4}
    collector._handle(f"csm/{DEVICE}/unreadable", json.dumps(answer).encode())
    for _ in range(2):
        status(collector, following=10, undelivered_from=10)
    assert [p[1] for p in collector.client.published] == ["reading aa 5-8"]


def test_logs_when_a_device_goes_offline(collector, caplog):
    caplog.set_level(logging.INFO)
    for payload in (b"1", b"0"):
        collector._handle(f"csm/{DEVICE}/online", payload)
    assert caplog.messages == [f"{DEVICE}: online", f"{DEVICE}: offline"]


def test_says_once_that_the_broker_cannot_be_reached(tmp_path, caplog, monkeypatch):
    caplog.set_level(logging.INFO)
    collector = Collector(Store(tmp_path / "readings.db"), "test")
    attempts = []

    def wait():
        attempts.append(1)
        if len(attempts) == 3:
            raise KeyboardInterrupt

    monkeypatch.setattr(collector.client, "_reconnect_wait", wait)
    with socket.create_server(("127.0.0.1", 0)) as unused:
        port = unused.getsockname()[1]
    with pytest.raises(KeyboardInterrupt):
        collector.run("127.0.0.1", port)
    connecting, warning = caplog.messages
    assert connecting == f"connecting to 127.0.0.1:{port}"
    assert warning.startswith("cannot reach the broker, trying again")
    assert "refused" in warning


@pytest.mark.parametrize(
    ("text", "address"),
    [
        ("localhost", ("localhost", 1883)),
        ("192.168.1.5:1884", ("192.168.1.5", 1884)),
        ("mqtt://my-broker.example/", ("my-broker.example", 1883)),
        ("mqtt://localhost:18512", ("localhost", 18512)),
    ],
)
def test_broker_address(text, address):
    assert _broker(text) == address


@pytest.mark.parametrize(
    "text", ["", ":1883", "a:b", "a:0", "a:65536", "mqtts://a", "u:p@a", "u@a"]
)
def test_unusable_broker_address(text):
    with pytest.raises(argparse.ArgumentTypeError):
        _broker(text)
