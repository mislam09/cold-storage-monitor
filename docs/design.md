# Design

## Structure

| Part | Contents |
| --- | --- |
| `components/coldcore` | All decisions: sensor protocol, validation, alerts, flash log, delivery. Plain C++20 without ESP-IDF. |
| `components/coldsim` | DS18B20 model, byte for byte. Used by the native tests and the QEMU build. |
| `src` | Tasks, drivers, NVS, network, MQTT client. |
| `receiver` | Host tool that stores readings in SQLite and reports gaps. |

`coldcore` reaches the outside through four small interfaces: `Flash`,
`OneWireBus`, `Transport` and `Lock`. The same source files are compiled into the
firmware and into the native tests.

## The logs are the state

There are two append-only logs, one for readings (1 MB) and one for events
(64 KB). An event record contains the complete alert state after the event. A
state change and its notification are therefore one flash write. No power cut can
separate them, so an alert is neither lost nor raised twice.

After a restart the device takes the state from the newest event and evaluates
the readings stored after it again. The time between the last reading before the
restart and the first one after it does not count towards the alert delay. The code
would count it if both readings had clock time, but the firmware takes its first
reading at once and starts the network last, so that reading never has it.

An event also contains the limits, the alert delay and the interval that hold from
then on. Readings are evaluated again under the rules under which they were taken,
even if the configuration changed since. A change of these settings is an event of
its own (`"type":"config"`), and so is the first start. If the device finds at
start-up that the saved settings differ from those in the newest event, it finishes
the old readings first and then stores the change. This covers a restart in the
moment of the change, and settings that were lost and fell back to the defaults.

The receiver needs the interval to tell a pause from a long interval. Every event
message contains it, because the configuration event may be overwritten by the time a
new receiver connects. If the readings log is replaced after damage, its first
reading causes a new configuration event.

## Flash log

Each 4 KB sector has a header (generation, first sequence number, erase count,
log id, CRC) and fixed-size slots:

```
sequence number | payload | CRC-32 | delivered
```

The CRC of a slot also covers the log id, which is not stored in the slot.

- `delivered` is 0xFFFFFFFF until the broker has acknowledged the record. Then it
  is programmed to 0 in place. An acknowledgement costs no erase.
- A record counts as stored after it has been read back and compared.
- A write torn by a power cut leaves a dead slot. The number is used again for
  the next record, so the numbering has no holes.
- A sector is always erased before it is opened, even if it looks blank. After an
  interrupted erase, cells can read as erased without being reliably so.
- Sectors are used in turn, which spreads wear evenly.
- When the log is full, the oldest sector is erased, delivered or not. The status
  message contains the oldest number still stored, so the receiver can tell
  overwritten readings from readings that are still to come.
- Any content is accepted at start-up. A sector with a damaged header is put back
  in its place with the help of the records in it. Their CRC shows that they belong
  to this log, and their numbers where the sector belongs.
- The number of a delivered record is never used again, even if the record or the
  header of the newest sector is damaged. Only if no header is readable at all, the
  device starts a new log with a new id.

The native power-cut test runs a scenario with three alerts, a door opening, a
shorter alert delay after it and several broker outages against a flash model. It
interrupts every write and erase in six ways: not started, partly done at a byte
boundary, partly done within a byte, random bits, all but the last byte, and
completed without a return. After each cut the device restarts and the received
data is compared with the truth. A second test cuts the power again during
recovery, with 1500 random seeds.

The model does not cover cells that were programmed so weakly that they read
differently from one time to the next.

## Delivery

At least once, not exactly once. MQTT QoS 1 is used, and a record is marked as
delivered only after the PUBACK. If the acknowledgement is lost, the record is
sent again. The receiver drops duplicates by device, log id and sequence number.
The log id changes when a device starts with an empty log, so numbers that start
again at 1 are not mistaken for duplicates.

- At most 8 messages are in flight. The backlog may use 6 of these places, so
  events and the newest reading do not wait behind it.
- Order: events, newest reading, the backlog from the oldest reading up, then
  records that a receiver asked for again.
  Readings can arrive out of order. The number and the time in them are
  authoritative.
- A session without an acknowledgement for 20 s is dropped. This finds a broker
  that keeps the connection open but no longer answers.
- Reconnects wait 1 s, doubling up to 60 s, with the upper half random. The wait
  is reset by an acknowledgement, not by a connection. A broker that accepts
  connections and then fails does not get a stream of retries.

### When the broker loses something

A PUBACK does not prove that the broker keeps the message. Mosquitto acknowledges
before it writes to disk, and with its default settings it forgets everything on a
restart. The device therefore keeps delivered records until their sector is needed
again, and the receiver checks for gaps:

1. The status message contains the oldest number still in flash, the next number,
   and `undelivered_from`. Everything below the last one has been acknowledged by
   the broker.
2. If the receiver misses a number in that range in two status messages in a row,
   it publishes `<stream> <log id> <first>-<last> ...`, with up to 8 ranges, to
   `csm/<device>/resend`. One status is not enough, because it can overtake
   readings that are still queued.
3. The device reads these records from flash and publishes them after its backlog.
   The request is not stored. If the connection drops, the next status leads to a
   new request.
4. If a record can no longer be read, the device says so on `csm/<device>/unreadable`.
   The receiver reports the number as lost and does not ask for it again.

If there are more than 8 gaps, they take turns. When a status names a new log, the
device has given up the old one, and `report` shows what is missing there as lost.

The receiver acknowledges a reading to the broker after SQLite has committed it,
and uses a persistent session. A receiver that is new to a device gets everything
the device still holds in the same way.

## Time

Every record has the boot number and the time since boot. Clock time is added if
it is known, and the receiver uses it as it is. The device asks a time server every
hour and corrects the drift of its crystal without further notice.

When the clock is first set, or moves by more than drift explains, the device stores
a `time` event. A difference counts as drift below 2 s, or below 100 ppm of the time
since the last synchronisation. The event contains the size of the step, the number
of the last reading before it and the id of the readings log. With it the receiver
dates readings taken before the first synchronisation. The log id is needed because
boot numbers start again at 1 when the flash is erased.

After a step the receiver also has to decide about the readings before it. The event
says whether the time server had agreed with the old clock at least once
(`"was_confirmed":true`):

- If not, there are two answers and the later one counts. The receiver moves the
  readings taken under the old clock by the size of the step.
- If it had, these readings keep their time. One wrong answer therefore cannot move
  a whole boot, and a right answer after it corrects only what lies in between.
  `report` names such a step, because one of the two times must be wrong. If the
  server was wrong for several synchronisations in a row, the readings taken in that
  time stay wrong.

Alert delays within one boot use the time since boot, so clock steps do not
affect them.

If a boot never sees a time server, its readings stay without a date. Their order
and spacing are still known.

## Sensor faults

| Status | Meaning |
| --- | --- |
| `no_device` | no answer to a reset, or the bus floats |
| `bus_shorted` | the data line stays low; an all-zero answer has a valid CRC and would read as 0 C |
| `crc_mismatch` | wrong checksum three times in a row |
| `power_on_value` | 85 C from a sensor that restarted and did not convert |
| `out_of_range` | outside `range_min_c` to `range_max_c` |
| `stuck` | the same value for `stuck_after_s` |
| `implausible_rate` | faster change than `max_rate_c_per_min`; accepted once several samples agree |

A faulty sample is stored as a fault and never has a temperature. It does not
clear a temperature alert.

## Tasks

| Task | Core | Priority | Stack | Reason |
| --- | --- | --- | --- | --- |
| sampler | 1 | 10 | 4096 | Highest of the application, away from Wi-Fi and lwIP on core 0. Owns sensor, validation and alerts. |
| mqtt | any | 6 | 6144 | The MQTT client library. Above comms, so that acknowledgements are handled before more is sent. |
| comms | 0 | 5 | 5120 | Delivery, reconnects, status, remote configuration. |
| console | 0 | 2 | 6144 | Serial commands. Holds one status document on its stack. |

The network is started last, by the main task, which then ends. An error is logged
and the start is repeated with increasing delays. If the firmware crashes three
times in a row, it measures for 10 minutes before it starts the network again,
because the network is the most likely cause. The counter is in NVS, and a normal
restart or one minute with the network running clears it.

The sampler and the comms task are watched by the task watchdog, which restarts
the device after 30 s without progress. The sampler never waits for the network.
What it shares with the other tasks is the lock of a log, held for one log
operation, and a short copy of its state for the status message.

Our own objects, queues and task stacks are static. The sampler does not allocate
memory itself. ESP-IDF 6.1.1 does: every flash write looks up the running
partition and allocates and frees 20 bytes for that. If this allocation fails,
the write still goes ahead. The sampler task holds exactly one heap block, its
registration with the watchdog. The QEMU test checks that there are no more.

## Full queues

| Queue | Length | When full |
| --- | --- | --- |
| readings and events in flash | 32,385 and 750 | Oldest sector is erased; the receiver reports the numbers as overwritten. |
| MQTT events to comms | 16 | The client waits 100 ms, then the event is dropped and counted. A lost acknowledgement leads to a timeout and a resend. |
| commands to the sampler | 4 | A new configuration is refused with "sampler busy". A clock update is dropped; the next one comes within the hour. |
| remote configuration | 1 | The newest message replaces a waiting one. |
| resend requests | 2 | The request is dropped. The receiver repeats it after the next status. |
