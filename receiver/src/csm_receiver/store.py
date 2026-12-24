"""SQLite store for readings and events.

Devices deliver at least once, so the same record can arrive several times. A
record is identified by device, stream, log id and sequence number. The log id
changes only when a device starts a new log, for example after its flash was
erased, and sequence numbers start again at 1 with it.
"""

import json
import re
import sqlite3
import time
from collections import defaultdict, deque
from collections.abc import Iterator, Sequence
from dataclasses import dataclass, replace
from itertools import pairwise, takewhile
from pathlib import Path

MAX_INTERVAL_S = 3600  # that the firmware accepts
PAUSE_INTERVALS = 1.5  # two readings that are further apart have a pause between them
OVERDUE_MARGIN_S = 30  # for delivery, before a reading that does not arrive is reported

SCHEMA = """
CREATE TABLE IF NOT EXISTS record (
    device TEXT NOT NULL,
    stream TEXT NOT NULL CHECK (stream IN ('reading', 'event')),
    log TEXT NOT NULL,
    seq INTEGER NOT NULL,
    boot INTEGER NOT NULL,
    up_ms INTEGER NOT NULL,
    ts INTEGER,
    temp_c REAL,
    fault TEXT,
    simulated INTEGER NOT NULL,
    body TEXT NOT NULL,
    received_at REAL NOT NULL,
    PRIMARY KEY (device, stream, log, seq)
) WITHOUT ROWID;

-- Copies that share an identity with a stored record but differ in content.
CREATE TABLE IF NOT EXISTS conflict (
    device TEXT NOT NULL,
    stream TEXT NOT NULL,
    log TEXT NOT NULL,
    seq INTEGER NOT NULL,
    body TEXT NOT NULL,
    received_at REAL NOT NULL
);

CREATE TABLE IF NOT EXISTS log_state (
    device TEXT NOT NULL,
    stream TEXT NOT NULL,
    log TEXT NOT NULL,
    duplicates INTEGER NOT NULL DEFAULT 0,
    oldest_seq INTEGER,
    next_seq INTEGER,
    undelivered_from INTEGER,
    PRIMARY KEY (device, stream, log)
) WITHOUT ROWID;

-- Numbers that the device has given to readings or events it can no longer read.
CREATE TABLE IF NOT EXISTS unreadable (
    device TEXT NOT NULL,
    stream TEXT NOT NULL,
    log TEXT NOT NULL,
    first INTEGER NOT NULL,
    last INTEGER NOT NULL,
    PRIMARY KEY (device, stream, log, first, last)
) WITHOUT ROWID;

-- The log that a device writes now. It has given up all earlier ones.
CREATE TABLE IF NOT EXISTS current_log (
    device TEXT NOT NULL,
    stream TEXT NOT NULL,
    log TEXT NOT NULL,
    PRIMARY KEY (device, stream)
) WITHOUT ROWID;

-- Version 0.9.0 dated the records here.
DROP VIEW IF EXISTS dated_record;
DROP VIEW IF EXISTS boot_clock;
"""


class InvalidRecord(ValueError):
    pass


@dataclass(frozen=True)
class Gap:
    first: int
    last: int
    reason: str  # "overwritten", "waiting", "unreceived", "unreadable" or "abandoned"

    @property
    def count(self) -> int:
        return self.last - self.first + 1


@dataclass(frozen=True)
class Pause:
    """Time without a measurement: the device was off, or it skipped samples."""

    after: int  # number of the reading before
    start: int | None  # its time, if known
    seconds: int
    restarted: bool


@dataclass(frozen=True)
class LogReport:
    device: str
    stream: str
    log: str
    first: int | None  # None: nothing received yet
    last: int | None
    received: int
    duplicates: int
    conflicts: int
    simulated: bool
    last_received: float | None  # clock of this host
    gaps: tuple[Gap, ...]


@dataclass(frozen=True)
class _ClockSet:
    before: int  # records with a lower number were taken before the clock was set
    offset_ms: int
    step_s: int
    was_confirmed: bool  # the time server had agreed with the clock before


class _Clock:
    """Finds the time of a record.

    The time in the record itself is the best one, because the device corrects the
    drift of its crystal all the time. It needs a correction only if the next answer
    of the time server in the same boot was a different time. If the server had
    confirmed the clock before that, the record keeps its time: a single wrong
    answer must not move a whole boot. A record without a time was taken before the
    first synchronisation and gets its time from there.

    Boot numbers start again when the flash is erased. So a time event applies only
    to the event log it is in, and to the readings log that it names.
    """

    def __init__(self, db: sqlite3.Connection) -> None:
        self._sets: dict[tuple, list[_ClockSet]] = defaultdict(list)
        for device, log, boot, seq, up_ms, ts, text in db.execute(
            "SELECT device, log, boot, seq, up_ms, ts, body FROM record"
            " WHERE stream = 'event' AND ts IS NOT NULL AND json_extract(body, '$.type') = 'time'"
            " ORDER BY device, log, seq"
        ):
            body = json.loads(text)
            applies_to = [("event", log, seq)]
            if "readings_log" in body:
                applies_to.append(("reading", body["readings_log"], body["reading"] + 1))
            step_s, was_confirmed = body.get("step_s", 0), body.get("was_confirmed", False)
            for stream, name, before in applies_to:
                self._sets[device, stream, name, boot].append(
                    _ClockSet(before, ts * 1000 - up_ms, step_s, was_confirmed)
                )

    def time(
        self, device: str, stream: str, log: str, seq: int, boot: int, up_ms: int, ts: int | None
    ) -> int | None:
        later = [s for s in self._sets.get((device, stream, log, boot), ()) if seq < s.before]
        if ts is None:
            if not later:
                return None
            ts = (up_ms + later.pop(0).offset_ms) // 1000
        return ts + sum(s.step_s for s in takewhile(lambda s: not s.was_confirmed, later))


class Store:
    def __init__(self, path: str | Path) -> None:
        self._db = sqlite3.connect(path)
        self._db.execute("PRAGMA journal_mode = WAL")
        self._db.execute("PRAGMA synchronous = FULL")
        self._db.executescript(SCHEMA)

    def close(self) -> None:
        self._db.close()

    def add(self, device: str, stream: str, payload: bytes) -> str:
        """Stores one record. Returns "new", "duplicate" or "conflict".

        When this returns, the record is on disk and may be acknowledged.
        """
        body = _parse(payload)
        _check_content(stream, body)
        key = (device, stream, _log_id(body), _integer(body, "seq"))
        boot, up_ms = _integer(body, "boot"), _integer(body, "up_ms", 2**42)
        text = json.dumps(body, sort_keys=True)
        now = time.time()
        with self._db:
            self._db.execute(
                "INSERT OR IGNORE INTO log_state (device, stream, log) VALUES (?, ?, ?)", key[:3]
            )
            inserted = self._db.execute(
                "INSERT OR IGNORE INTO record VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                (
                    *key,
                    boot,
                    up_ms,
                    body.get("ts"),
                    body.get("temp_c"),
                    body.get("fault"),
                    int(body.get("sim", False)),
                    text,
                    now,
                ),
            ).rowcount
            if inserted:
                return "new"
            (stored,) = self._db.execute(
                "SELECT body FROM record WHERE device = ? AND stream = ? AND log = ? AND seq = ?",
                key,
            ).fetchone()
            # Firmware that was updated in between may send more fields.
            before = json.loads(stored)
            if not (before.items() <= body.items() or body.items() <= before.items()):
                self._db.execute(
                    "INSERT INTO conflict VALUES (?, ?, ?, ?, ?, ?)", (*key, text, now)
                )
                return "conflict"
            self._db.execute(
                "UPDATE log_state SET duplicates = duplicates + 1"
                " WHERE device = ? AND stream = ? AND log = ?",
                key[:3],
            )
            return "duplicate"

    def update_status(self, device: str, payload: bytes) -> list[tuple[str, str]]:
        """Remembers what a device still holds. Returns its current streams and logs."""
        body = _parse(payload)
        rows = []
        for stream, name in (("reading", "readings"), ("event", "events")):
            state = body.get(name)
            if not isinstance(state, dict):
                raise InvalidRecord(f"status without {name}")
            numbers = [_integer(state, n) for n in ("oldest_seq", "next_seq", "undelivered_from")]
            rows.append((device, stream, _log_id(state), *numbers))
        with self._db:
            self._db.executemany(
                "INSERT INTO log_state"
                " (device, stream, log, oldest_seq, next_seq, undelivered_from)"
                " VALUES (?, ?, ?, ?, ?, ?)"
                " ON CONFLICT DO UPDATE SET oldest_seq = excluded.oldest_seq,"
                " next_seq = excluded.next_seq, undelivered_from = excluded.undelivered_from",
                rows,
            )
            self._db.executemany(
                "INSERT OR REPLACE INTO current_log VALUES (?, ?, ?)", [r[:3] for r in rows]
            )
        return [(stream, log) for _, stream, log, *_ in rows]

    def mark_unreadable(self, device: str, payload: bytes) -> None:
        """Remembers the answer of a device that cannot send some records again."""
        body = _parse(payload)
        if body.get("stream") not in ("reading", "event"):
            raise InvalidRecord("stream is neither reading nor event")
        first, last = _integer(body, "first"), _integer(body, "last")
        with self._db:
            self._db.execute(
                "INSERT OR IGNORE INTO unreadable VALUES (?, ?, ?, ?, ?)",
                (device, body["stream"], _log_id(body), first, last),
            )

    def report(self) -> list[LogReport]:
        out = []
        for *key, duplicates, first, last, received, simulated, newest in self._db.execute(
            "SELECT device, stream, log, duplicates, MIN(seq), MAX(seq), COUNT(seq),"
            " MAX(simulated), MAX(received_at)"
            " FROM log_state LEFT JOIN record USING (device, stream, log)"
            " GROUP BY device, stream, log ORDER BY device, stream DESC, MIN(received_at)"
        ).fetchall():
            gaps = tuple(self._gaps(key, 1))
            if not received and not gaps:
                continue  # a log that is still empty
            (conflicts,) = self._db.execute(
                "SELECT COUNT(*) FROM conflict WHERE device = ? AND stream = ? AND log = ?", key
            ).fetchone()
            out.append(
                LogReport(
                    *key,
                    first,
                    last,
                    received,
                    duplicates,
                    conflicts,
                    bool(simulated),
                    newest,
                    gaps,
                )
            )
        return out

    def unreceived(self, device: str, stream: str, log: str) -> list[Gap]:
        """Gaps that will not close by themselves, but that the device can fill.

        A receiver that is new to a device misses everything the device still holds.
        """
        key = (device, stream, log)
        (oldest,) = self._db.execute(
            "SELECT oldest_seq FROM log_state WHERE device = ? AND stream = ? AND log = ?", key
        ).fetchone()
        return [g for g in self._gaps(key, oldest) if g.reason == "unreceived"]

    def pauses(self, device: str, log: str) -> tuple[list[Pause], int]:
        """Pauses in a readings log, and the number of restarts of unknown length.

        Complete numbering proves that every reading arrived. It says nothing
        about the time in which the device took none. A pause is a distance of more
        than one and a half intervals between two consecutive readings.
        """
        changes = deque(self._intervals(device, log))
        # As long as the interval is unknown, only what no interval explains.
        interval = MAX_INTERVAL_S
        pauses, unknown = [], 0
        clock = _Clock(self._db)
        dated = (
            (seq, boot, up_ms, clock.time(device, "reading", log, seq, boot, up_ms, ts))
            for seq, boot, up_ms, ts in self._db.execute(
                "SELECT seq, boot, up_ms, ts FROM record"
                " WHERE device = ? AND stream = 'reading' AND log = ? ORDER BY seq",
                (device, log),
            )
        )
        for (seq, boot, up_ms, start), (next_seq, next_boot, next_up_ms, end) in pairwise(dated):
            while changes and changes[0][0] < seq:
                interval = changes.popleft()[1]
            longest = interval
            # Another event between two changes after this reading has a lower number.
            while changes and changes[0][0] <= seq:
                interval = changes.popleft()[1]
                longest = max(longest, interval)
            if next_seq != seq + 1:
                continue  # reported as a gap
            if boot == next_boot:
                seconds = (next_up_ms - up_ms) / 1000
            elif start is not None and end is not None:
                seconds = end - start
            else:
                unknown += 1
                continue
            if seconds > PAUSE_INTERVALS * longest:
                pauses.append(Pause(seq, start, round(seconds), boot != next_boot))
        return pauses, unknown

    def silent_for(self, device: str, log: str) -> int | None:
        """Seconds since the last reading arrived, if the next one is overdue.

        None for all logs of a device except the one that received a reading last.
        """
        newest, received_at = self._db.execute(
            "SELECT log, received_at FROM record WHERE device = ? AND stream = 'reading'"
            " ORDER BY received_at DESC LIMIT 1",
            (device,),
        ).fetchone() or (None, 0)
        if newest != log:
            return None
        intervals = self._intervals(device, log)
        interval = intervals[-1][1] if intervals else MAX_INTERVAL_S
        seconds = time.time() - received_at
        overdue = seconds > PAUSE_INTERVALS * interval + OVERDUE_MARGIN_S
        return round(seconds) if overdue else None

    def interval_known_from(self, device: str, log: str) -> int | None:
        """The first reading after which `pauses` knows the interval."""
        after, _ = next(iter(self._intervals(device, log)), (None, None))
        return None if after is None else after + 1

    def _intervals(self, device: str, log: str) -> list[tuple[int, int]]:
        """Pairs of a number and the interval that holds for the readings after it.

        A configuration event changes the interval after its reading. At any other
        event the interval did not change, so it held at that reading already.
        """
        return self._db.execute(
            "SELECT json_extract(body, '$.reading')"
            " - (json_extract(body, '$.type') IS NOT 'config'),"
            " json_extract(body, '$.interval_s') FROM record"
            " WHERE device = ? AND stream = 'event'"
            " AND json_extract(body, '$.interval_s') IS NOT NULL"
            " AND json_extract(body, '$.readings_log') = ? ORDER BY boot, seq",
            (device, log),
        ).fetchall()

    def disputed_steps(self, device: str, log: str) -> list[tuple[int, int]]:
        """Clock steps in a readings log against a time that was confirmed before.

        One of the two times is wrong, and nothing tells which. Each step is given as
        the number of the last reading before it and its size in seconds.
        """
        return self._db.execute(
            "SELECT json_extract(body, '$.reading'), json_extract(body, '$.step_s') FROM record"
            " WHERE device = ? AND stream = 'event' AND json_extract(body, '$.type') = 'time'"
            " AND json_extract(body, '$.was_confirmed')"
            " AND json_extract(body, '$.readings_log') = ? ORDER BY boot, seq",
            (device, log),
        ).fetchall()

    def _gaps(self, key: Sequence[str], start: int) -> Iterator[Gap]:
        """Missing numbers from `start` up, as far as they are known to exist."""
        oldest, following, undelivered_from = self._db.execute(
            "SELECT oldest_seq, next_seq, undelivered_from FROM log_state"
            " WHERE device = ? AND stream = ? AND log = ?",
            key,
        ).fetchone()
        missing = self._db.execute(
            "SELECT previous + 1, seq - 1 FROM ("
            " SELECT seq, LAG(seq) OVER (ORDER BY seq) AS previous FROM record"
            " WHERE device = ? AND stream = ? AND log = ? AND seq >= ?) WHERE seq > previous + 1",
            (*key, start),
        ).fetchall()
        if following is not None:
            first, last = self._db.execute(
                "SELECT COALESCE(MIN(seq), ?), COALESCE(MAX(seq), 0) FROM record"
                " WHERE device = ? AND stream = ? AND log = ? AND seq >= ?",
                (following, *key, start),
            ).fetchone()
            missing.insert(0, (oldest, first - 1))
            if last:
                missing.append((last + 1, following - 1))
        unreadable = self._db.execute(
            "SELECT first, last FROM unreadable WHERE device = ? AND stream = ? AND log = ?"
            " ORDER BY first",
            key,
        ).fetchall()
        current = self._db.execute(
            "SELECT log FROM current_log WHERE device = ? AND stream = ?", key[:2]
        ).fetchone()
        abandoned = current is not None and current[0] != key[2]
        for lower, upper in missing:
            for gap in _classify(lower, upper, oldest, undelivered_from):
                if gap.reason == "overwritten":
                    yield gap
                elif abandoned:
                    yield replace(gap, reason="abandoned")
                else:
                    yield from _split(gap, unreadable)

    def events(self, *types: str) -> Iterator[tuple[str, int | None, dict]]:
        """All events of these types, each with its corrected time if that is known."""
        for device, *_, moment, text in self._dated("event", "body"):
            body = json.loads(text)
            if body.get("type") in types:
                yield device, moment, body

    def readings(self) -> Iterator[tuple]:
        """Device, log, number, boot, time since boot, time, temperature, fault, simulated."""
        yield from self._dated("reading", "temp_c, fault, simulated")

    def _dated(self, stream: str, columns: str) -> Iterator[tuple]:
        """Device, log, number, boot, time since boot, time, `columns`; log after log."""
        clock = _Clock(self._db)
        for device, log, seq, boot, up_ms, ts, *rest in self._db.execute(
            f"SELECT device, log, seq, boot, up_ms, ts, {columns} FROM record JOIN ("
            " SELECT device, log, MIN(received_at) AS began FROM record WHERE stream = ?1"
            " GROUP BY device, log) USING (device, log)"
            " WHERE stream = ?1 ORDER BY device, began, log, seq",
            (stream,),
        ):
            moment = clock.time(device, stream, log, seq, boot, up_ms, ts)
            yield device, log, seq, boot, up_ms, moment, *rest


def _parse(payload: bytes) -> dict:
    try:
        body = json.loads(payload)
    except (ValueError, RecursionError) as error:
        raise InvalidRecord(f"not JSON: {error}") from error
    if not isinstance(body, dict):
        raise InvalidRecord("not a JSON object")
    return body


# A message that made the receiver fail would not be acknowledged, and the broker
# would send it again after every restart. Whatever is stored must therefore be
# usable by every command.


def _integer(body: dict, name: str, limit: int = 2**32) -> int:
    value = body.get(name)
    if type(value) is not int or not 0 <= value < limit:
        raise InvalidRecord(f"{name} is not a valid number")
    return value


def _log_id(body: dict, name: str = "log") -> str:
    value = body.get(name)
    if not isinstance(value, str) or not re.fullmatch("[0-9a-f]{1,8}", value):
        raise InvalidRecord(f"{name} is not a valid log id")
    return value


def _check_content(stream: str, body: dict) -> None:
    if "ts" in body:
        _integer(body, "ts")
    if not isinstance(body.get("sim", False), bool):
        raise InvalidRecord("sim is not valid")
    is_alert = stream == "event" and body.get("type") == "alert"
    for name in ("temp_c", "high_c", "high_peak_c", "low_c", "low_peak_c", "hysteresis_c"):
        value = body.get(name, 0)
        if type(value) not in (int, float) or not abs(value) < 1000:
            raise InvalidRecord(f"{name} is not a temperature")
    if not re.fullmatch("[a-z_]+", str(body.get("fault", "none"))):
        raise InvalidRecord("fault is not a valid name")
    if (stream == "reading" or is_alert) and ("temp_c" in body) == ("fault" in body):
        raise InvalidRecord("neither a temperature nor a fault, or both")
    if "readings_log" in body:
        _log_id(body, "readings_log")
        _integer(body, "reading")
    if "interval_s" in body:
        _integer(body, "interval_s")
    if "step_s" in body and (type(body["step_s"]) is not int or not abs(body["step_s"]) < 2**32):
        raise InvalidRecord("step_s is not a valid number")
    if "was_confirmed" in body and (body["was_confirmed"] is not True or "step_s" not in body):
        raise InvalidRecord("was_confirmed is not valid")
    if stream == "event" and body.get("type") == "config":
        for name in ("reading", "interval_s", "delay_s", "fault_samples"):
            _integer(body, name)
        for name in ("high_c", "low_c", "hysteresis_c"):
            if name not in body:
                raise InvalidRecord(f"configuration without {name}")
        _log_id(body, "readings_log")
    if is_alert:
        _integer(body, "reading")
        for side in ("high", "low"):
            if (f"{side}_c" in body) != (f"{side}_peak_c" in body):
                raise InvalidRecord("a limit without a peak, or the reverse")
        for name in ("raised", "cleared"):
            if not isinstance(body.get(name), list):
                raise InvalidRecord(f"{name} is not a list")


def _split(gap: Gap, unreadable: list[tuple[int, int]]) -> Iterator[Gap]:
    """Separates what the device can no longer read from the rest of a gap."""
    first = gap.first
    for lower, upper in unreadable:
        lower, upper = max(lower, first), min(upper, gap.last)
        if lower > upper:
            continue
        if first < lower:
            yield Gap(first, lower - 1, gap.reason)
        yield Gap(lower, upper, "unreadable")
        first = upper + 1
    if first <= gap.last:
        yield Gap(first, gap.last, gap.reason)


def _classify(
    first: int, last: int, oldest: int | None, undelivered_from: int | None
) -> Iterator[Gap]:
    """Splits a gap by what the device said about these numbers."""
    for limit, reason in ((oldest, "overwritten"), (undelivered_from, "unreceived")):
        if limit is not None and first < limit and first <= last:
            yield Gap(first, min(last, limit - 1), reason)
            first = limit
    if first <= last:
        yield Gap(first, last, "waiting")
