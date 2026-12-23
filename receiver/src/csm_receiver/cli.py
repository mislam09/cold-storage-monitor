"""Command line: collect, report, alerts, export."""

import argparse
import contextlib
import csv
import os
import sys
from datetime import UTC, datetime
from pathlib import Path

from .collect import Collector, configure_logging, describe_alert
from .store import Store


def _time(moment: int | None) -> str:
    if moment is None:
        return "unsynchronised"
    return datetime.fromtimestamp(moment, UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def _collect(args: argparse.Namespace) -> int:
    configure_logging()
    host, _, port = args.broker.partition(":")
    collector = Collector(Store(args.db), args.client_id)
    if args.username:
        collector.client.username_pw_set(args.username, os.environ.get("CSM_MQTT_PASSWORD"))
    with contextlib.suppress(KeyboardInterrupt):
        collector.run(host, int(port or 1883))
    return 0


def _report(args: argparse.Namespace) -> int:
    reports = _open(args.db).report()
    if not reports:
        print("no records")
        return 1
    complete = True
    for r in reports:
        kind = "readings" if r.stream == "reading" else "events"
        note = ", simulated" if r.simulated else ""
        print(f"{r.device}  {kind}, log {r.log}{note}")
        print(f"  numbers {r.first}..{r.last}, received {r.received}, duplicates {r.duplicates}")
        for gap in r.gaps:
            complete = complete and gap.reason == "waiting"
            print(f"  missing {gap.first}..{gap.last} ({gap.count}): {EXPLANATION[gap.reason]}")
        if r.conflicts:
            complete = False
            print(f"  {r.conflicts} records arrived with a number that was already in use")
        if not r.gaps and not r.conflicts:
            print("  complete")
    return 0 if complete else 1


EXPLANATION = {
    "overwritten": "lost, the device buffer was full",
    "waiting": "still stored on the device",
    "unaccounted": "lost, not stored on the device any more",
}


def _alerts(args: argparse.Namespace) -> int:
    for device, moment, event in _open(args.db).alerts():
        print(describe_alert(device, _time(moment), event), end="")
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
    collect.add_argument("--broker", default="localhost:1883", metavar="HOST[:PORT]")
    collect.add_argument("--client-id", default="csm-receiver", help="keep it stable between runs")
    collect.add_argument("--username", help="the password is read from CSM_MQTT_PASSWORD")
    command(
        "report", _report, "show missing numbers and duplicates; exit status 1 if data was lost"
    )
    command("alerts", _alerts, "list alert events")
    command("export", _export, "write all readings as CSV")

    args = parser.parse_args()
    sys.exit(args.run(args))
