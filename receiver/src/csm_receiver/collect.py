"""Subscribes to all devices and writes every record to the store."""

import json
import logging
import sys

import paho.mqtt.client as mqtt

from .store import Gap, InvalidRecord, Store

log = logging.getLogger("csm-receiver")

TOPICS = [
    ("csm/+/reading", 1),
    ("csm/+/event", 1),
    ("csm/+/status", 0),
    ("csm/+/unreadable", 0),
    ("csm/+/online", 0),
]
MAX_RANGES = 8  # that the firmware accepts in one request


class Collector:
    """Acknowledges a message only after it was committed.

    The session is persistent: while the receiver is down, the broker keeps
    readings for it, within the limits set in the broker.
    """

    def __init__(self, store: Store, client_id: str) -> None:
        self._store = store
        self._gaps_before: dict[tuple[str, str, str], list[Gap]] = {}
        self._asked_up_to: dict[tuple[str, str, str], int] = {}
        self.client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=client_id,
            clean_session=False,
            manual_ack=True,
        )
        self._unreachable = False
        self.client.on_connect = self._on_connect
        self.client.on_connect_fail = self._on_connect_fail
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message

    def run(self, host: str, port: int) -> None:
        log.info("connecting to %s:%d", host, port)
        self.client.reconnect_delay_set(1, 30)
        self.client.connect_async(host, port)
        self.client.loop_forever(retry_first_connection=True)

    def _on_connect(self, client, _userdata, _flags, reason, _properties) -> None:
        if reason.is_failure:
            log.error("broker refused the connection: %s", reason)
            return
        self._unreachable = False
        log.info("connected")
        client.subscribe(TOPICS)

    def _on_connect_fail(self, _client, _userdata) -> None:
        if not self._unreachable:  # once, not at every attempt
            log.warning(
                "cannot reach the broker, trying again until it answers: %s", sys.exception()
            )
        self._unreachable = True

    def _on_disconnect(self, _client, _userdata, _flags, reason, _properties) -> None:
        log.warning("disconnected: %s", reason)

    def _on_message(self, client, _userdata, message: mqtt.MQTTMessage) -> None:
        self._handle(message.topic, message.payload)
        client.ack(message.mid, message.qos)

    def _handle(self, topic: str, payload: bytes) -> None:
        _, device, stream = topic.split("/")
        try:
            if stream == "status":
                for stream_name, record_log in self._store.update_status(device, payload):
                    self._recover(device, stream_name, record_log)
                return
            if stream == "online":
                # The broker sends "0" for a device that has gone without a word.
                if payload == b"1":
                    log.info("%s: online", device)
                else:
                    log.warning("%s: offline", device)
                return
            if stream == "unreadable":
                self._store.mark_unreadable(device, payload)
                return
            result = self._store.add(device, stream, payload)
        except InvalidRecord as error:
            # It would arrive again unchanged, so it is dropped here.
            log.error("%s: dropped invalid message: %s", topic, error)
            return
        if result == "conflict":
            log.error("%s: a different record with the same number is stored already", topic)
        if stream == "event" and result == "new":
            print(describe_event(device, None, json.loads(payload)) or "", end="", flush=True)

    def _recover(self, device: str, stream: str, record_log: str) -> None:
        """Asks for records that the broker acknowledged but never passed on.

        A status can overtake readings that the broker is still sending. So a gap
        counts only if the status before showed it too, and nothing is requested
        while all of them are closing from the front.
        """
        key = (device, stream, record_log)
        before = self._gaps_before.get(key, [])
        gaps = self._gaps_before[key] = self._store.unreceived(*key)
        known = [g for g in gaps if any(b.first <= g.first <= b.last for b in before)]
        if not {g.first for g in known} & {b.first for b in before}:
            return
        # Every gap gets its turn, even if the device leaves some requests unanswered.
        asked = self._asked_up_to.get(key, 0)
        known.sort(key=lambda g: (g.first <= asked, g.first))
        self._asked_up_to[key] = known[:MAX_RANGES][-1].first
        ranges = " ".join(f"{g.first}-{g.last}" for g in known[:MAX_RANGES])
        log.warning("%s: asking again for %ss %s", device, stream, ranges)
        self.client.publish(f"csm/{device}/resend", f"{stream} {record_log} {ranges}", qos=1)


def describe_event(device: str, moment: str | None, event: dict) -> str | None:
    """One line for an alert or a new configuration, None for anything else."""
    simulated = " [simulated]" if event.get("sim") else ""
    prefix = f"{moment}  {device}" if moment else device
    if event.get("type") == "config":
        return (
            f"{prefix}  limits {event['low_c']:.1f} to {event['high_c']:.1f} C, "
            f"hysteresis {event['hysteresis_c']:.1f} C, delay {event['delay_s']} s, "
            f"interval {event['interval_s']} s (after reading {event['reading']}){simulated}\n"
        )
    if event.get("type") != "alert":
        return None
    changes = [f"{c} raised" for c in event["raised"]] + [f"{c} cleared" for c in event["cleared"]]
    value = f"{event['temp_c']:.3f} C" if "temp_c" in event else f"fault: {event['fault']}"
    details = [f"reading {event['reading']}", value]
    for side in ("high", "low"):
        if f"{side}_c" in event:
            details.append(
                f"limit {event[f'{side}_c']:.1f} C, worst {event[f'{side}_peak_c']:.2f} C"
            )
    return f"{prefix}  {', '.join(changes)} ({'; '.join(details)}){simulated}\n"


def configure_logging() -> None:
    logging.basicConfig(
        stream=sys.stderr, level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s"
    )
