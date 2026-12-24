import json
import sys

import pytest

from csm_receiver import cli
from csm_receiver.collect import describe_event
from csm_receiver.store import Gap, InvalidRecord, Pause, Store

DEVICE = "csm-1"


@pytest.fixture
def store(tmp_path):
    s = Store(tmp_path / "t.db")
    yield s
    s.close()


def reading(seq, *, boot=1, up_ms=None, log="aa", temp_c=4.0, **extra):
    body = {"log": log, "seq": seq, "boot": boot, "up_ms": up_ms or seq * 1000, **extra}
    if "fault" not in extra:
        body["temp_c"] = temp_c
    return json.dumps(body).encode()


def time_event(seq, boot, up_ms, ts, *, after=0, step_s=0, log="aa", **extra):
    """The clock was set after reading `after` of readings log `log`."""
    body = {
        "log": f"e{log}", "seq": seq, "boot": boot, "up_ms": up_ms, "ts": ts, "type": "time",
        "step_s": step_s, "readings_log": log, "reading": after, **extra,
    }  # fmt: skip
    return json.dumps(body).encode()


def status(oldest, following, undelivered_from, log="aa"):
    state = {
        "log": log, "oldest_seq": oldest, "next_seq": following,
        "undelivered_from": undelivered_from,
    }  # fmt: skip
    return json.dumps({"readings": state, "events": {**state, "log": "ee"}}).encode()


def only_log(store, stream="reading"):
    (report,) = [r for r in store.report() if r.stream == stream]
    return report


def test_duplicates_are_counted_not_stored(store):
    assert store.add(DEVICE, "reading", reading(1)) == "new"
    assert store.add(DEVICE, "reading", reading(1)) == "duplicate"
    report = only_log(store)
    assert (report.received, report.duplicates, report.gaps) == (1, 1, ())


def test_same_number_with_other_content_is_a_conflict(store):
    store.add(DEVICE, "reading", reading(1, temp_c=4.0))
    assert store.add(DEVICE, "reading", reading(1, temp_c=9.0)) == "conflict"
    assert only_log(store).conflicts == 1
    assert next(store.readings())[6] == 4.0


def test_same_record_with_a_new_field_is_a_duplicate(store):
    # The device was updated before the first copy was acknowledged.
    store.add(DEVICE, "event", time_event(1, 1, 5, 1790000000))
    updated = time_event(1, 1, 5, 1790000000, interval_s=60)
    assert store.add(DEVICE, "event", updated) == "duplicate"
    other = time_event(1, 1, 6, 1790000000, interval_s=60)
    assert store.add(DEVICE, "event", other) == "conflict"


def test_streams_logs_and_devices_have_separate_numbers(store):
    store.add(DEVICE, "reading", reading(1))
    assert store.add(DEVICE, "reading", reading(1, log="bb")) == "new"
    assert store.add("csm-2", "reading", reading(1)) == "new"
    assert store.add(DEVICE, "event", time_event(1, 1, 5, 1790000000)) == "new"


def test_gap_reasons(store):
    for seq in (1, 2, 10, 11, 20):
        store.add(DEVICE, "reading", reading(seq))
    assert [g.reason for g in only_log(store).gaps] == ["waiting", "waiting"]

    store.update_status(DEVICE, status(oldest=6, following=23, undelivered_from=8))
    assert only_log(store).gaps == (
        Gap(3, 5, "overwritten"),
        Gap(6, 7, "unreceived"),
        Gap(8, 9, "waiting"),
        Gap(12, 19, "waiting"),
        Gap(21, 22, "waiting"),
    )
    store.update_status(DEVICE, status(oldest=6, following=21, undelivered_from=21))
    assert only_log(store).gaps == (
        Gap(3, 5, "overwritten"),
        Gap(6, 9, "unreceived"),
        Gap(12, 19, "unreceived"),
    )


def unreadable(first, last, stream="reading"):
    return json.dumps({"stream": stream, "log": "aa", "first": first, "last": last}).encode()


def test_records_that_the_device_cannot_read_are_lost(store):
    for seq in (1, 9):
        store.add(DEVICE, "reading", reading(seq))
    store.update_status(DEVICE, status(oldest=3, following=12, undelivered_from=12))
    store.mark_unreadable(DEVICE, unreadable(6, 7))
    store.mark_unreadable(DEVICE, unreadable(11, 11))
    store.mark_unreadable(DEVICE, unreadable(4, 5, stream="event"))
    assert only_log(store).gaps == (
        Gap(2, 2, "overwritten"),
        Gap(3, 5, "unreceived"),
        Gap(6, 7, "unreadable"),
        Gap(8, 8, "unreceived"),
        Gap(10, 10, "unreceived"),
        Gap(11, 11, "unreadable"),
    )


def test_gaps_in_a_log_that_was_given_up_are_final(store):
    store.update_status(DEVICE, status(oldest=1, following=5, undelivered_from=3))
    assert [g.reason for g in only_log(store).gaps] == ["unreceived", "waiting"]
    store.update_status(DEVICE, status(oldest=1, following=1, undelivered_from=1, log="bb"))
    assert only_log(store).gaps == (Gap(1, 2, "abandoned"), Gap(3, 4, "abandoned"))
    # One that was still in the broker.
    store.add(DEVICE, "reading", reading(3))
    assert only_log(store).gaps == (Gap(1, 2, "abandoned"), Gap(4, 4, "abandoned"))


def test_records_before_the_first_received_one_are_missing(store):
    store.update_status(DEVICE, status(oldest=3, following=9, undelivered_from=7))
    assert only_log(store).received == 0
    assert only_log(store).gaps == (Gap(3, 6, "unreceived"), Gap(7, 8, "waiting"))
    assert store.unreceived(DEVICE, "event", "ee") == [Gap(3, 6, "unreceived")]
    store.add(DEVICE, "reading", reading(5))
    assert only_log(store).gaps == (
        Gap(3, 4, "unreceived"),
        Gap(6, 6, "unreceived"),
        Gap(7, 8, "waiting"),
    )


def test_empty_log_is_not_reported(store):
    store.update_status(DEVICE, status(oldest=1, following=1, undelivered_from=1))
    assert store.report() == []


def test_gap_at_the_oldest_record_is_found(store):
    # Number 4 is missing and is the oldest one that the device still holds.
    for seq in (1, 2, 3, 5):
        store.add(DEVICE, "reading", reading(seq))
    store.update_status(DEVICE, status(oldest=4, following=6, undelivered_from=6))
    assert store.unreceived(DEVICE, "reading", "aa") == [Gap(4, 4, "unreceived")]


def test_late_backlog_closes_the_gap(store):
    for seq in (5, 1, 2, 3, 4):
        store.add(DEVICE, "reading", reading(seq))
    assert only_log(store).gaps == ()


def test_readings_before_time_sync_are_dated_later(store):
    store.add(DEVICE, "reading", reading(1, boot=1, up_ms=10_000))
    store.add(DEVICE, "reading", reading(2, boot=2, up_ms=10_000))
    store.add(DEVICE, "event", time_event(1, boot=1, up_ms=70_000, ts=1790000060, after=1))
    first, second = store.readings()
    assert first[5] == 1790000000
    assert second[5] is None


def test_clock_steps_correct_what_was_dated_before_them(store):
    # The time server is right, then a year behind for a while, then right again.
    year = 365 * 86400
    store.add(DEVICE, "reading", reading(1, up_ms=10_000))
    store.add(DEVICE, "event", time_event(1, 1, 20_000, 1790000020, after=1))
    store.add(DEVICE, "reading", reading(2, up_ms=30_000, ts=1790000030))
    store.add(DEVICE, "event", time_event(2, 1, 40_000, 1790000040 - year, after=2, step_s=-year))
    store.add(DEVICE, "reading", reading(3, up_ms=50_000, ts=1790000050 - year))
    alert = {
        "log": "eaa", "seq": 3, "boot": 1, "up_ms": 50_000, "ts": 1790000050 - year,
        "type": "alert", "raised": ["low"], "cleared": [], "reading": 3, "temp_c": 1.0,
    }  # fmt: skip
    store.add(DEVICE, "event", json.dumps(alert).encode())
    store.add(DEVICE, "event", time_event(4, 1, 60_000, 1790000060, after=3, step_s=year))
    store.add(DEVICE, "reading", reading(4, up_ms=70_000, ts=1790000070))
    assert [r[5] - 1790000000 for r in store.readings()] == [10, 30, 50, 70]
    assert next(store.events("alert"))[1] == 1790000050


def test_one_wrong_answer_does_not_shift_readings_under_a_confirmed_clock(store):
    # The time server agreed with the clock several times. Then it is an hour ahead
    # once, and the device restarts before it is asked again.
    start, hour = 1790000000, 3600
    store.add(DEVICE, "reading", reading(1, up_ms=10_000))
    store.add(DEVICE, "event", time_event(1, 1, 20_000, start + 20, after=1))
    store.add(DEVICE, "reading", reading(2, up_ms=30_000, ts=start + 30))
    wrong = {"after": 2, "step_s": hour, "was_confirmed": True}
    store.add(DEVICE, "event", time_event(2, 1, 40_000, start + 40 + hour, **wrong))
    store.add(DEVICE, "reading", reading(3, up_ms=50_000, ts=start + 50 + hour))
    store.add(DEVICE, "event", time_event(3, 2, 5_000, start + 65, after=3))
    store.add(DEVICE, "reading", reading(4, boot=2, up_ms=10_000, ts=start + 70))
    assert [r[5] - start for r in store.readings()] == [10, 30, 50 + hour, 70]
    assert store.disputed_steps(DEVICE, "aa") == [(2, hour)]


def test_a_right_answer_after_the_wrong_one_corrects_only_what_lies_between(store):
    start, hour = 1790000000, 3600
    store.add(DEVICE, "event", time_event(1, 1, 0, start))
    store.add(DEVICE, "reading", reading(1, up_ms=10_000, ts=start + 10))
    wrong = {"after": 1, "step_s": hour, "was_confirmed": True}
    store.add(DEVICE, "event", time_event(2, 1, 20_000, start + 20 + hour, **wrong))
    store.add(DEVICE, "reading", reading(2, up_ms=30_000, ts=start + 30 + hour))
    store.add(DEVICE, "event", time_event(3, 1, 40_000, start + 40, after=2, step_s=-hour))
    store.add(DEVICE, "reading", reading(3, up_ms=50_000, ts=start + 50))
    assert [r[5] - start for r in store.readings()] == [10, 30, 50]


@pytest.mark.parametrize("change", [{"was_confirmed": "yes"}, {"step_s": None}, {"reading": None}])
def test_unusable_time_events_are_refused(store, change):
    body = json.loads(time_event(1, 1, 5, 1790000000, step_s=60, was_confirmed=True)) | change
    with pytest.raises(InvalidRecord):
        store.add(DEVICE, "event", json.dumps(body).encode())


def config_event(seq, after, interval_s):
    body = {
        "log": "eaa", "seq": seq, "boot": 1, "up_ms": 0, "type": "config",
        "readings_log": "aa", "reading": after, "high_c": 8.0, "low_c": 2.0, "hysteresis_c": 0.5,
        "delay_s": 900, "fault_samples": 3, "interval_s": interval_s,
    }  # fmt: skip
    return json.dumps(body).encode()


def test_pauses_are_reported_even_if_numbering_is_complete(store):
    start = 1790000000
    store.add(DEVICE, "event", config_event(1, after=0, interval_s=60))
    store.add(DEVICE, "reading", reading(1, boot=1, up_ms=1000, ts=start))
    store.add(DEVICE, "reading", reading(2, boot=1, up_ms=61_005, ts=start + 60))
    store.add(DEVICE, "reading", reading(3, boot=2, up_ms=1000, ts=start + 7260))
    store.add(DEVICE, "reading", reading(4, boot=2, up_ms=121_000, ts=start + 7380))
    store.add(DEVICE, "reading", reading(5, boot=3, up_ms=1000))
    store.add(DEVICE, "reading", reading(6, boot=3, up_ms=181_000))
    assert only_log(store).gaps == ()
    assert store.pauses(DEVICE, "aa") == (
        [
            Pause(2, start + 60, 7200, True),
            Pause(3, start + 7260, 120, False),
            Pause(5, None, 180, False),
        ],
        1,
    )


def test_any_event_tells_the_interval(store):
    # A new receiver, and the configuration event was overwritten on the device.
    for seq, second in enumerate((0, 1800, 3600, 5400, 5460), start=1):
        store.add(DEVICE, "reading", reading(seq, up_ms=1000 * second + 5))
    assert store.interval_known_from(DEVICE, "aa") is None
    store.add(DEVICE, "event", time_event(251, 1, 3_700_000, 1790000000, after=3, interval_s=60))
    assert store.interval_known_from(DEVICE, "aa") == 3
    assert store.pauses(DEVICE, "aa") == ([Pause(3, 1789999900, 1800, False)], 0)
    store.add(DEVICE, "event", config_event(1, after=0, interval_s=60))
    untyped = json.loads(config_event(2, after=4, interval_s=60))
    del untyped["type"]
    store.add(DEVICE, "event", json.dumps(untyped).encode())
    assert store.interval_known_from(DEVICE, "aa") == 1
    assert [p.after for p in store.pauses(DEVICE, "aa")[0]] == [1, 2, 3]


def test_report_says_where_it_cannot_judge_pauses(store, monkeypatch, capsys, tmp_path):
    def report():
        monkeypatch.setattr(sys, "argv", ["csm-receiver", "report", "--db", str(tmp_path / "t.db")])
        with pytest.raises(SystemExit) as end:
            cli.main()
        assert end.value.code == 0
        return capsys.readouterr().out

    note = "sampling interval unknown"
    for seq in (1, 2, 3):
        store.add(DEVICE, "reading", reading(seq, up_ms=seq * 1_800_000))
    assert f"{note}: pauses up to 1:30:00 are not listed" in report()
    store.add(DEVICE, "event", time_event(251, 1, 3_700_000, 1790000000, after=2, interval_s=60))
    text = report()
    assert f"{note} before number 2: pauses up to 1:30:00 are not listed there" in text
    assert "no reading for 0:30:00 after number 2" in text
    store.add(DEVICE, "event", config_event(1, after=0, interval_s=60))
    assert note not in report()


def test_report_says_that_a_device_has_gone_silent(store, monkeypatch, capsys, tmp_path):
    now = 1790000000.0
    monkeypatch.setattr("time.time", lambda: now)

    def report():
        monkeypatch.setattr(sys, "argv", ["csm-receiver", "report", "--db", str(tmp_path / "t.db")])
        with pytest.raises(SystemExit) as end:
            cli.main()
        return end.value.code, capsys.readouterr().out

    store.add(DEVICE, "event", config_event(1, after=0, interval_s=60))
    store.add(DEVICE, "reading", reading(1))
    now += 120  # the next one may be on its way
    code, text = report()
    assert (code, "nothing received" in text) == (0, False)
    now += 1
    code, text = report()
    assert code == 1
    assert "complete up to number 1\n  nothing received for 0:02:01\n" in text

    # Other devices and a log that was replaced do not matter.
    store.add("csm-2", "reading", reading(1))
    assert report()[1].count("nothing received") == 1
    store.add(DEVICE, "reading", reading(1, log="bb"))
    code, text = report()
    assert (code, "nothing received" in text) == (0, False)
    # Without a known interval it can be the longest one.
    now += 5430
    assert report()[0] == 0
    now += 1
    assert report()[1].count("nothing received for 1:30:31") == 2


def test_silence_is_judged_by_the_newest_interval(store, monkeypatch):
    now = 1790000000.0
    monkeypatch.setattr("time.time", lambda: now)
    store.add(DEVICE, "event", config_event(1, after=0, interval_s=2))
    store.add(DEVICE, "reading", reading(1))
    now += 100
    assert store.silent_for(DEVICE, "aa") == 100
    store.add(DEVICE, "event", config_event(2, after=1, interval_s=600))
    assert store.silent_for(DEVICE, "aa") is None


def test_the_configured_interval_is_not_a_pause(store):
    # 600 s, then 10 s from number 3 on, then 600 s again after number 5.
    for seq, (after, interval_s) in enumerate(((0, 600), (3, 10), (5, 600)), start=1):
        store.add(DEVICE, "event", config_event(seq, after, interval_s))
    for seq, second in enumerate((0, 600, 1200, 1700, 1710, 2310, 2910), start=1):
        store.add(DEVICE, "reading", reading(seq, up_ms=1000 * second + 5))
    assert store.pauses(DEVICE, "aa") == ([], 0)


def test_a_time_event_between_two_changes_does_not_hide_the_new_interval(store):
    # All three after number 2: another limit, the clock is set, 40 s instead of 15 s.
    store.add(DEVICE, "event", config_event(1, after=0, interval_s=15))
    store.add(DEVICE, "event", config_event(2, after=2, interval_s=15))
    store.add(DEVICE, "event", time_event(3, 1, 16_000, 1790000000, after=2, interval_s=15))
    store.add(DEVICE, "event", config_event(4, after=2, interval_s=40))
    for seq, second in enumerate((0, 15, 55, 95), start=1):
        store.add(DEVICE, "reading", reading(seq, up_ms=1000 * second + 5))
    assert store.pauses(DEVICE, "aa") == ([], 0)


def test_missing_numbers_are_not_skipped_samples(store):
    store.add(DEVICE, "event", config_event(1, after=0, interval_s=60))
    store.add(DEVICE, "reading", reading(1, up_ms=1000))
    store.add(DEVICE, "reading", reading(9, up_ms=481_000))
    assert store.pauses(DEVICE, "aa") == ([], 0)


def test_without_a_known_interval_no_pause_is_claimed(store):
    for seq in (1, 2, 3):
        store.add(DEVICE, "reading", reading(seq, up_ms=seq * 3_600_000))
    store.add(DEVICE, "reading", reading(4, up_ms=10 * 3_600_000))
    assert store.pauses(DEVICE, "aa") == ([Pause(3, None, 7 * 3600, False)], 0)


@pytest.mark.parametrize("change", [{"interval_s": None}, {"high_c": "x"}, {"readings_log": 7}])
def test_unusable_configuration_events_are_refused(store, change):
    body = json.loads(config_event(1, after=0, interval_s=60)) | change
    with pytest.raises(InvalidRecord):
        store.add(DEVICE, "event", json.dumps(body).encode())


def test_fault_has_no_temperature(store):
    store.add(DEVICE, "reading", reading(1, fault="no_device"))
    row = next(store.readings())
    assert row[6] is None
    assert row[7] == "no_device"


@pytest.mark.parametrize(
    "payload", [b"", b"{", b"[1]", b'{"seq": 1}', b"[" * 100_000, b"\xff\xfe", b'{"readings": 1}']
)
def test_messages_that_are_no_records_are_refused(store, payload):
    with pytest.raises(InvalidRecord):
        store.add(DEVICE, "reading", payload)
    with pytest.raises(InvalidRecord):
        store.update_status(DEVICE, payload)
    with pytest.raises(InvalidRecord):
        store.mark_unreadable(DEVICE, payload)
    assert store.report() == []


@pytest.mark.parametrize(
    "change",
    [
        {"seq": "x"},
        {"seq": -1},
        {"seq": 10**30},
        {"seq": True},
        {"up_ms": 2**60},
        {"ts": "now"},
        {"log": "\ud800"},
        {"temp_c": "warm"},
        {"temp_c": float("nan")},
        {"temp_c": None},
        {"fault": "no_device"},
        {"sim": None},
        {"sim": "yes"},
        {"sim": 10**400},
    ],
)
def test_readings_with_unusable_fields_are_refused(store, change):
    body = json.loads(reading(1)) | change
    with pytest.raises(InvalidRecord):
        store.add(DEVICE, "reading", json.dumps(body).encode())
    assert store.report() == []


@pytest.mark.parametrize("missing", ["raised", "cleared", "reading", "temp_c", "high_peak_c"])
def test_incomplete_alerts_are_refused(store, missing):
    body = {
        "log": "ee", "seq": 1, "boot": 1, "up_ms": 1, "type": "alert", "raised": ["high"],
        "cleared": [], "reading": 7, "temp_c": 9.0, "high_c": 8.0, "high_peak_c": 9.5,
    }  # fmt: skip
    assert "limit 8.0 C, worst 9.50 C" in describe_event(DEVICE, None, body)
    del body[missing]
    with pytest.raises(InvalidRecord):
        store.add(DEVICE, "event", json.dumps(body).encode())


def test_records_survive_reopening(tmp_path):
    first = Store(tmp_path / "t.db")
    first.add(DEVICE, "reading", reading(1))
    first.close()
    second = Store(tmp_path / "t.db")
    assert second.add(DEVICE, "reading", reading(1)) == "duplicate"
    second.close()


def test_logs_with_the_same_boot_number_keep_their_own_time(store):
    # The flash was erased between the two, so boot 1 exists twice.
    for log, start in (("aa", 1790000000), ("bb", 1792592000)):
        store.add(DEVICE, "reading", reading(1, log=log, up_ms=10_000))
        store.add(DEVICE, "reading", reading(2, log=log, up_ms=70_000, ts=start + 70))
        store.add(DEVICE, "event", time_event(1, 1, 40_000, start + 40, after=1, log=log))
    assert [r[5] for r in store.readings()] == [
        1790000010, 1790000070, 1792592010, 1792592070,
    ]  # fmt: skip


def test_time_from_the_device_is_kept_during_a_long_uptime(store):
    # The crystal is 20 ppm fast. The device corrects that every hour and says so
    # only in the readings.
    start, month = 1790000000, 30 * 86400
    store.add(DEVICE, "event", time_event(1, 1, 0, start))
    store.add(DEVICE, "reading", reading(1, up_ms=round(month * 1000 * 1.00002), ts=start + month))
    assert next(store.readings())[5] == start + month
