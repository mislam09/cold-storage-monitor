"""Stores readings from Cold Storage Monitor devices and reports gaps."""

import argparse
import contextlib
import csv
import os
import re
import sys
from datetime import UTC, datetime, timedelta
from pathlib import Path

from .collect import Collector, configure_logging, describe_event
from .store import MAX_INTERVAL_S, PAUSE_INTERVALS, LogReport, Pause, Store


def _time(moment: int) -> str:
    return datetime.fromtimestamp(moment, UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def _broker(text: str) -> tuple[str, int]:
    """Host and port. The device wants mqtt:// in front, so it is accepted here too."""
    host, _, port = text.removeprefix("mqtt://").removesuffix("/").partition(":")
    port = port or "1883"
    if not re.fullmatch(r"[\w.-]+", host) or not port.isdecimal() or not 0 < int(port) < 65536:
        raise argparse.ArgumentTypeError("expected HOST[:PORT]")
    return host, int(port)


def _collect(args: argparse.Namespace) -> int:
    configure_logging()
    collector = Collector(Store(args.db), args.client_id)
    if args.username:
        collector.client.username_pw_set(args.username, os.environ.get("CSM_MQTT_PASSWORD"))
    with contextlib.suppress(KeyboardInterrupt):
        collector.run(*args.broker)
    return 0


def _report(args: argparse.Namespace) -> int:
    store = _open(args.db)
    reports = store.report()
    if not reports:
        print("no records")
        return 1
    complete = True
    for r in reports:
        kind = "readings" if r.stream == "reading" else "events"
        note = ", simulated" if r.simulated else ""
        print(f"{r.device}  {kind}, log {r.log}{note}")
        if r.received:
            print(
                f"  numbers {r.first}..{r.last}, received {r.received}, duplicates {r.duplicates}"
            )
            print(f"  last received {_time(int(r.last_received))}")
        else:
            print("  nothing received")
        for gap in r.gaps:
            complete = complete and gap.reason == "waiting"
            print(f"  missing {gap.first}..{gap.last} ({gap.count}): {EXPLANATION[gap.reason]}")
        if r.conflicts:
            complete = False
            print(f"  {r.conflicts} records arrived with a number that was already in use")
        silent_s = store.silent_for(r.device, r.log) if r.stream == "reading" else None
        if not r.gaps and not r.conflicts:
            print("  complete" if silent_s is None else f"  complete up to number {r.last}")
        if silent_s is not None:
            complete = False
            print(f"  nothing received for {timedelta(seconds=silent_s)}")
        if r.stream == "reading":
            _print_pauses(*store.pauses(r.device, r.log))
            _print_unknown_interval(r, store.interval_known_from(r.device, r.log))
            for after, step_s in store.disputed_steps(r.device, r.log):
                print(
                    f"  clock moved by {step_s:+d} s after number {after}, against an earlier"
                    " confirmed time: one of the two is wrong"
                )
    return 0 if complete else 1


EXPLANATION = {
    "overwritten": "lost, the device buffer was full",
    "waiting": "still stored on the device",
    "unreceived": "not received, collect asks the device to send them again",
    "unreadable": "lost, damaged in the flash of the device",
    "abandoned": "lost, the device has started a new log since",
}


def _print_pauses(pauses: list[Pause], unknown: int) -> None:
    for p in pauses:
        reason = "device restarted" if p.restarted else "samples skipped"
        length = timedelta(seconds=p.seconds)
        where = f"after number {p.after}" + (f", {_time(p.start)}" if p.start is not None else "")
        print(f"  no reading for {length} {where}: {reason}")
    if unknown:
        print(f"  restarts before the clock was set, pause of unknown length: {unknown}")


def _print_unknown_interval(r: LogReport, known_from: int | None) -> None:
    if not r.received or (known_from is not None and known_from <= r.first):
        return
    before, there = ("", "") if known_from is None else (f" before number {known_from}", " there")
    limit = timedelta(seconds=PAUSE_INTERVALS * MAX_INTERVAL_S)
    print(f"  sampling interval unknown{before}: pauses up to {limit} are not listed{there}")


def _alerts(args: argparse.Namespace) -> int:
    for device, moment, event in _open(args.db).events("alert", "config"):
        undated = f"boot {event['boot']} +{event['up_ms'] / 1000:.0f} s"
        when = undated if moment is None else _time(moment)
        print(describe_event(device, when, event), end="")
    return 0


def _export(args: argparse.Namespace) -> int:
    writer = csv.writer(sys.stdout)
    writer.writerow(
        ["device", "log", "seq", "boot", "up_ms", "time_utc", "temp_c", "fault", "simulated"]
    )
    for device, log, seq, boot, up_ms, moment, temp_c, fault, simulated in _open(
        args.db
    ).readings():
        writer.writerow(
            [
                device,
                log,
                seq,
                boot,
                up_ms,
                "" if moment is None else _time(moment),
                "" if temp_c is None else f"{temp_c:.3f}",
                fault or "",
                simulated,
            ]
        )
    return 0


def _open(path: str) -> Store:
    if not Path(path).is_file():
        sys.exit(f"csm-receiver: no database at {path}")
    return Store(path)


def main() -> None:
    parser = argparse.ArgumentParser(prog="csm-receiver", description=__doc__)
    commands = parser.add_subparsers(required=True, metavar="command")

    def command(name, run, text):
        sub = commands.add_parser(name, help=text, description=text)
        sub.add_argument("--db", default="readings.db", help="SQLite file (default: %(default)s)")
        sub.set_defaults(run=run)
        return sub

    collect = command("collect", _collect, "receive and store records until interrupted")
    collect.add_argument("--broker", type=_broker, default="localhost:1883", metavar="HOST[:PORT]")
    collect.add_argument("--client-id", default="csm-receiver", help="keep it stable between runs")
    collect.add_argument("--username", help="the password is read from CSM_MQTT_PASSWORD")
    command(
        "report",
        _report,
        "show missing numbers and pauses; exit status 1 if data was lost or readings stay away",
    )
    command("alerts", _alerts, "list alerts and changes of the limits")
    command("export", _export, "write all readings as CSV")

    args = parser.parse_args()
    sys.exit(args.run(args))
