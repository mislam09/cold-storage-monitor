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
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path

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
    pending INTEGER,
    PRIMARY KEY (device, stream, log)
) WITHOUT ROWID;

-- The clock of a boot, from its newest time event. A later synchronisation
-- replaces an earlier one, so readings taken under a wrong clock are corrected.
CREATE VIEW IF NOT EXISTS boot_clock AS
SELECT device, boot, ts * 1000 - up_ms AS offset_ms, MAX(seq)
FROM record
WHERE stream = 'event' AND ts IS NOT NULL AND json_extract(body, '$.type') = 'time'
GROUP BY device, boot;

CREATE VIEW IF NOT EXISTS dated_record AS
SELECT r.*, COALESCE((r.up_ms + c.offset_ms) / 1000, r.ts) AS time
FROM record r LEFT JOIN boot_clock c USING (device, boot);
"""


class InvalidRecord(ValueError):
    pass


@dataclass(frozen=True)
class Gap:
    first: int
    last: int
    reason: str  # "overwritten", "waiting" or "unaccounted"

    @property
    def count(self) -> int:
        return self.last - self.first + 1


@dataclass(frozen=True)
class Pause:
    """Time without a measurement: the device was off, or it skipped samples."""

    start: int  # time of the reading before
    end: int  # time of the reading after
    restarted: bool


@dataclass(frozen=True)
class LogReport:
    device: str
    stream: str
    log: str
    first: int
    last: int
    received: int
    duplicates: int
    conflicts: int
    simulated: bool
    last_received: int  # clock of this host
    gaps: tuple[Gap, ...]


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
            if stored != text:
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

    def update_status(self, device: str, payload: bytes) -> None:
        """Remembers which sequence numbers a device still holds."""
        body = _parse(payload)
        rows = []
        for stream, name in (("reading", "readings"), ("event", "events")):
            state = body.get(name)
            if not isinstance(state, dict):
                raise InvalidRecord(f"status without {name}")
            numbers = [_integer(state, n) for n in ("oldest_seq", "next_seq", "pending")]
            rows.append((device, stream, _log_id(state), *numbers))
        with self._db:
            self._db.executemany(
                "INSERT INTO log_state (device, stream, log, oldest_seq, next_seq, pending)"
                " VALUES (?, ?, ?, ?, ?, ?)"
                " ON CONFLICT DO UPDATE SET oldest_seq = excluded.oldest_seq,"
                " next_seq = excluded.next_seq, pending = excluded.pending",
                rows,
            )

    def report(self) -> list[LogReport]:
        out = []
        for device, stream, log, first, last, received, simulated, newest in self._db.execute(
            "SELECT device, stream, log, MIN(seq), MAX(seq), COUNT(*), MAX(simulated),"
            " MAX(received_at)"
            " FROM record GROUP BY device, stream, log"
            " ORDER BY device, stream DESC, MIN(received_at)"
        ).fetchall():
            key = (device, stream, log)
            duplicates, oldest, following, pending = self._db.execute(
                "SELECT duplicates, oldest_seq, next_seq, pending FROM log_state"
                " WHERE device = ? AND stream = ? AND log = ?",
                key,
            ).fetchone()
            (conflicts,) = self._db.execute(
                "SELECT COUNT(*) FROM conflict WHERE device = ? AND stream = ? AND log = ?", key
            ).fetchone()
            missing = list(self._missing(key))
            if following is not None and following - 1 > last:
                missing.append((last + 1, following - 1))
            gaps = tuple(g for m in missing for g in _classify(*m, oldest, pending))
            out.append(
                LogReport(
                    device,
                    stream,
                    log,
                    first,
                    last,
                    received,
                    duplicates,
                    conflicts,
                    bool(simulated),
                    int(newest),
                    gaps,
                )
            )
        return out

    def pauses(self, device: str, log: str, longer_than: int) -> tuple[list[Pause], int]:
        """Pauses in a readings log, and the number of restarts of unknown length.

        Complete numbering proves that every reading arrived. It says nothing
        about the time in which the device took none.
        """
        pauses, unknown = [], 0
        for boot, moment, previous_boot, previous in self._db.execute(
            "SELECT boot, time, LAG(boot) OVER w, LAG(time) OVER w"
            " FROM dated_record WHERE device = ? AND stream = 'reading' AND log = ?"
            " WINDOW w AS (ORDER BY seq) ORDER BY seq",
            (device, log),
        ):
            if previous_boot is None:
                continue
            if moment is None or previous is None:
                unknown += boot != previous_boot
            elif moment - previous > longer_than:
                pauses.append(Pause(previous, moment, boot != previous_boot))
        return pauses, unknown

    def _missing(self, key: tuple[str, str, str]) -> Iterator[tuple[int, int]]:
        yield from self._db.execute(
            "SELECT previous + 1, seq - 1 FROM ("
            " SELECT seq, LAG(seq) OVER (ORDER BY seq) AS previous FROM record"
            " WHERE device = ? AND stream = ? AND log = ?) WHERE seq > previous + 1",
            key,
        )

    def alerts(self) -> Iterator[tuple[str, int | None, dict]]:
        """All alert events, each with its corrected time if that is known."""
        for device, moment, body in self._db.execute(
            "SELECT device, time, body FROM dated_record"
            " WHERE stream = 'event' AND json_extract(body, '$.type') = 'alert'"
            " ORDER BY device, received_at, seq"
        ):
            yield device, moment, json.loads(body)

    def readings(self) -> Iterator[tuple]:
        yield from self._db.execute(
            "SELECT device, log, seq, boot, up_ms, time, temp_c, fault, simulated"
            " FROM dated_record WHERE stream = 'reading' ORDER BY device, boot, up_ms"
        )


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


def _log_id(body: dict) -> str:
    value = body.get("log")
    if not isinstance(value, str) or not re.fullmatch("[0-9a-f]{1,8}", value):
        raise InvalidRecord("log is not a valid log id")
    return value


def _check_content(stream: str, body: dict) -> None:
    if "ts" in body:
        _integer(body, "ts")
    for name in ("temp_c", "high_c", "high_peak_c", "low_c", "low_peak_c"):
        value = body.get(name, 0)
        if type(value) not in (int, float) or not abs(value) < 1000:
            raise InvalidRecord(f"{name} is not a temperature")
    if ("high_c" in body) != ("high_peak_c" in body) or ("low_c" in body) != ("low_peak_c" in body):
        raise InvalidRecord("a limit without a peak, or the reverse")
    if not re.fullmatch("[a-z_]+", str(body.get("fault", "none"))):
        raise InvalidRecord("fault is not a valid name")
    is_alert = stream == "event" and body.get("type") == "alert"
    if (stream == "reading" or is_alert) and ("temp_c" in body) == ("fault" in body):
        raise InvalidRecord("neither a temperature nor a fault, or both")
    if is_alert:
        _integer(body, "reading")
        for name in ("raised", "cleared"):
            if not isinstance(body.get(name), list):
                raise InvalidRecord(f"{name} is not a list")


def _classify(first: int, last: int, oldest: int | None, pending: int | None) -> Iterator[Gap]:
    """Splits a gap at the oldest record that the device still holds."""
    if oldest is not None and first < oldest:
        yield Gap(first, min(last, oldest - 1), "overwritten")
        first = oldest
    if first <= last:
        yield Gap(first, last, "unaccounted" if pending == 0 else "waiting")
