# Cold Storage Monitor

ESP32 firmware that measures the temperature in a refrigerator, freezer or cold
room and raises an alert when it stays outside the limits. Every reading is written
to flash first and sent to an MQTT broker when there is a connection. Network outages
and power cuts do not lose stored readings while the buffer lasts, and the receiver
shows any gap.

It is meant for people who run their own MQTT broker and want readings they can
check for gaps. It comes with a command-line receiver that stores readings in
SQLite. There is no dashboard.

**No physical ESP32 has run this firmware yet.** All results below come from native
tests and from Espressif's QEMU. See [what was tested where](#what-was-tested-where).

## What it does

- Samples a DS18B20 sensor at a fixed interval, independent of the network.
- Stores each reading in a flash log with a sequence number and a CRC. The buffer
  holds 32,385 readings, which is 22 days at one per minute.
- Raises high and low temperature alerts after a configurable delay, so that an
  opened door does not cause one. An alert that is open during a restart stays
  open and is not raised twice. New limits apply to new readings only.
- Recognises a missing, shorted, stuck or implausible sensor. A sensor fault is
  its own alert and is never reported as a temperature.
- Sends stored readings after a reconnect, without holding up new readings and
  alerts. If the broker loses readings that it had accepted, the receiver asks the
  device for them again.
- Is configured over MQTT or the serial console, without reflashing.

This is what the receiver shows after a run in QEMU in which the broker was away
for 80 seconds, the temperature rose, the power was cut, and the sensor was
unplugged for a while. Sampling interval and alert delay were set to 2 s and 10 s.

```
$ csm-receiver report
csm-000000  readings, log 1ea32b05, simulated
  numbers 1..84, received 84, duplicates 0
  last received 2026-12-23T21:30:07Z
  complete
  no reading for 0:00:18 after number 46, 2026-12-23T21:28:33Z: device restarted
csm-000000  events, log a961e187, simulated
  numbers 1..9, received 9, duplicates 0
  last received 2026-12-23T21:29:59Z
  complete

$ csm-receiver alerts
2026-12-23T21:26:56Z  csm-000000  limits 2.0 to 8.0 C, hysteresis 0.5 C, delay 900 s, interval 60 s (after reading 0) [simulated]
2026-12-23T21:27:04Z  csm-000000  limits 2.0 to 8.0 C, hysteresis 0.5 C, delay 10 s, interval 2 s (after reading 1) [simulated]
2026-12-23T21:28:21Z  csm-000000  high raised (reading 40; 9.500 C; limit 8.0 C, worst 9.56 C) [simulated]
2026-12-23T21:29:30Z  csm-000000  high cleared (reading 66; 4.000 C; limit 8.0 C, worst 9.56 C) [simulated]
2026-12-23T21:29:44Z  csm-000000  sensor_fault raised (reading 73; fault: no_device) [simulated]
2026-12-23T21:29:58Z  csm-000000  sensor_fault cleared (reading 80; 4.000 C) [simulated]
```

## Try it without hardware

You need [PlatformIO Core](https://docs.platformio.org/en/latest/core/installation/index.html),
[uv](https://docs.astral.sh/uv/), mosquitto, and the `qemu-xtensa` build from
[Espressif's QEMU releases](https://github.com/espressif/qemu/releases). That QEMU
needs a few libraries, and does not start without them:

```sh
brew install mosquitto libgcrypt pixman sdl2-compat        # macOS
sudo apt install mosquitto mosquitto-clients libsdl2-2.0-0 \
    libslirp0 libpixman-1-0 libgcrypt20 libglib2.0-0       # Debian, Ubuntu
```

On Debian and Ubuntu the package starts a broker of its own on port 1883. Stop it
with `sudo systemctl stop mosquitto`. The first firmware build downloads ESP-IDF
and takes several minutes. The path of the checkout must not contain spaces;
ESP-IDF does not support them.

```sh
git clone https://github.com/mislam09/cold-storage-monitor
cd cold-storage-monitor
pio run -e qemu
export CSM_QEMU=/path/to/qemu/bin/qemu-system-xtensa

mosquitto -c receiver/mosquitto.conf              # terminal 1
uv run --project receiver csm-receiver collect    # terminal 2
uv run --project receiver test/qemu/run.py        # terminal 3
```

In terminal 3, type into the firmware's console:

```
broker mqtt://10.0.2.2
set interval_s=2 delay_s=10
restart
```

Wait for the line `comms: connected`. What is typed during the restart is lost. Then
enter these one at a time and watch terminal 2:

```
sim temp 9
sim fault open
sim fault none
status
```

The high alert comes up to half a minute after `sim temp 9`, the sensor alert a few
seconds after `sim fault open`.

Stop mosquitto or press Ctrl-C in terminal 3 at any moment, start it again, and
look at `uv run --project receiver csm-receiver report`. The settings and readings
are in `flash.bin`. Delete that file to start with a new device.

## Install the receiver

Each [release](https://github.com/mislam09/cold-storage-monitor/releases/latest) has
the receiver as a wheel. This puts the command `csm-receiver` on your path:

```sh
uv tool install <URL of the .whl file>
csm-receiver collect --broker <host>    # receive and store until interrupted
csm-receiver report                     # gaps, pauses, devices that went silent
csm-receiver alerts                     # alerts and changes of the limits
csm-receiver export > readings.csv      # all readings as CSV
```

All of them use `readings.db` in the current directory unless `--db` names another
file.

## Run it on an ESP32

[docs/hardware.md](docs/hardware.md) has the parts, the wiring and a bring-up
checklist. In short: DS18B20 on GPIO 4 with a 4.7 kOhm pull-up, then

```sh
pio run -e esp32 -t upload
pio device monitor
```

and `wifi <ssid> <password>`, `broker mqtt://<host>`, `restart` on the console.

The broker settings in `receiver/mosquitto.conf` accept connections from the same
machine only. The comments in the file say what to change for a real device. The
receiver can also run on another machine: `csm-receiver collect --broker <host>`.

## Configuration

Use `set` on the console, or publish the same text to `csm/<device>/config/set`.
Several values can be changed at once. They are checked together and applied
together or not at all. The result appears on `csm/<device>/config/state`.

```sh
mosquitto_pub -t csm/csm-a1b2c3/config/set -m 'high_c=-15 low_c=-25 delay_s=1800'
```

| Key | Default | Meaning |
| --- | --- | --- |
| `interval_s` | 60 | time between readings, 1 to 3600 |
| `high_c`, `low_c` | 8, 2 | limits |
| `hysteresis_c` | 0.5 | how far back inside the limit clears an alert |
| `delay_s` | 900 | how long an excursion lasts before the alert |
| `fault_samples` | 3 | faulty readings in a row before the sensor alert |
| `range_min_c`, `range_max_c` | -40, 60 | values outside are a sensor fault |
| `max_rate_c_per_min` | 10 | faster changes are a sensor fault |
| `stuck_after_s` | 21600 | an unchanged value for this long is a sensor fault, 0 disables |

## Messages

| Topic | Content |
| --- | --- |
| `csm/<device>/reading` | one reading, QoS 1 |
| `csm/<device>/event` | alert raised or cleared, clock set, or limits or interval changed, QoS 1 |
| `csm/<device>/status` | device state once a minute, retained |
| `csm/<device>/online` | `1`, or `0` as last will, retained |
| `csm/<device>/resend` | request of a receiver: `reading 1ea32b05 8-12 20-20` |
| `csm/<device>/unreadable` | answer to it, if records are damaged in flash |

```json
{"log":"1ea32b05","seq":66,"boot":3,"up_ms":39122,"ts":1798061370,"sim":true,"temp_c":4.000}
```

Delivery is **at least once**: after a lost acknowledgement the same reading
arrives twice. A receiver must drop duplicates by device, `log` and `seq`, as
`csm-receiver` does.

## How it works

One task samples and writes to flash. Another one reads from flash and talks to the
broker. A reading counts as delivered only after the broker's PUBACK, and it stays in
flash until its space is needed. The alert state is stored in the same flash write as
the alert message, so a power cut cannot separate them. Readings taken before the
clock is set are dated afterwards from the time since boot.

The network is started last. If that fails it is tried again, and if it crashes the
firmware three times in a row, the device measures for ten minutes before the next
attempt.

[docs/design.md](docs/design.md) explains the flash format, the order of delivery, the
tasks, and what happens when each queue is full.

## Limits

- It is not a certified monitoring device, and nothing here claims compliance with
  a food, pharmaceutical or medical rule. Do not use it as the only protection for
  goods that matter.
- MQTT runs without TLS. Keep the broker on a trusted network. Wi-Fi and broker
  passwords are stored unencrypted in flash.
- One DS18B20 per device, with its own supply wire.
- If the buffer is full, the oldest readings are overwritten, whether they were
  delivered or not. The receiver reports which ones it misses.
- Recovery of readings that the broker lost needs `csm-receiver collect`, or another
  client that sends the same request. It starts after the second status message,
  which takes one to two minutes.
- Update all receivers to 0.11.0 before the devices. An older receiver reports events
  that an updated device sends again as records with a number that was already in use,
  and this stays in its database.
- `report` says `nothing received for ...` and ends with exit status 1 if the last
  reading of a device came more than one and a half intervals and 30 seconds ago. It
  cannot tell whether the device, the network, the broker or `collect` is at fault. It
  goes on doing so for a device that you no longer use.
- Nothing between the last reading before a restart and the first one after it counts
  towards `delay_s`, however long the power was off. A device that restarts more often
  than it samples raises no high or low alert, unless `delay_s` is 0.
- There is no battery. While the power is off nothing is measured. `report` lists
  such pauses if they are longer than one and a half sampling intervals. If it does not
  know the interval, for example because the events of that time are overwritten, it says
  so and lists only pauses of more than 90 minutes there.
- A reading that is damaged in flash is lost. `report` names it.
- Dates are only as good as the time server. A single wrong answer is corrected by the
  next right one. If the device restarts before that, or the server gives the same wrong
  time twice, the readings taken in the meantime keep the wrong date. So do the readings
  before it if the server had answered only once since the device started. `report`
  shows when the server contradicted a time that it had confirmed.
- If the settings partition is damaged, the device keeps measuring with default
  limits, but Wi-Fi and broker must be entered again.
- No update over the air. The log partitions do not work with ESP32 flash
  encryption, because acknowledgements are written into existing records.

## What was tested where

| | Native tests | QEMU | Physical ESP32 |
| --- | --- | --- | --- |
| Alert rules, validation, configuration | yes | yes | no |
| Flash log | yes, power cut at every write and erase | yes, emulator killed and restarted | no |
| Delivery, reconnects, broker that stops answering or loses its data | yes, simulated broker | yes, mosquitto | no |
| FreeRTOS tasks, watchdog, NVS, MQTT client | no | yes | no |
| 1-Wire driver | no | yes, against a simulated sensor on the emulated UART | no |
| 1-Wire signal timing on a real cable | no | no | no |
| Wi-Fi | no | no, QEMU has emulated Ethernet instead | no |
| Real flash chip, brownout, long runs | no | no | no |

QEMU runs the complete firmware image. The `qemu` build differs from the
production build in two drivers: a simulated DS18B20 and Ethernet instead of
Wi-Fi. Its readings are marked `"sim":true` in flash and on MQTT. The production
image is also started in QEMU, without a network. Since QEMU has no radio, the Wi-Fi
driver aborts there, which is used to test that measuring goes on after such a crash.

## Tests

```sh
pio test -e native            # logic, flash log, power cuts, with ASan and UBSan
pio test -e native_tsan       # sampler and uplink in parallel, with TSan
(cd receiver && uv run pytest)

pio run -e qemu -e esp32      # images for the next step
uv run --project receiver pytest test/qemu -n 4
```

`test/qemu/soak.py` goes on for longer: it cuts the power, kills the broker,
disturbs the sensor and changes the limits at random, then checks numbering and
alerts.

The QEMU tests start mosquitto on ports 18510 and up (`CSM_TEST_PORT`). One of
them runs a time server on UDP port 123. Linux allows that after
`sudo sysctl -w net.ipv4.ip_unprivileged_port_start=123`. CI runs all of the
above except the soak run on every push.

## Measurements

Taken on 2026-12-23 on an Apple M6 Mac (12 cores, 32 GB, other work running).

Production image, `pio run -e esp32`:

| | |
| --- | --- |
| Flash | 889,555 bytes, 57 % of the 1.5 MB application partition |
| RAM, static | 64,184 bytes, including task stacks and log tables |

`qemu` image, `uv run --project receiver test/qemu/measure.py`:

| | |
| --- | --- |
| Reading buffer | 32,385 readings: 540 hours at one per minute, 9 hours at one per second |
| Smallest free stack | sampler 2408 of 4096 bytes, comms 3272 of 5120, console 2436 of 6144, mqtt 4836 of 6144 |
| Heap | 235,748 bytes free, 225,772 at the lowest |
| Backlog | 32 readings delivered in 0.8 s |

The stack and heap figures are the lowest of two runs. They are from a build without
Wi-Fi, and the delivery time is that of an emulator and a broker on the same machine.
They have to be measured again on hardware.

The power-cut test covers 626 flash operations, each interrupted in 6 ways (3756
runs), and about 127,000 further restarts at random moments. No stored reading was
lost and none arrived altered. Every alert was raised and cleared once, except that
this is not checked in the 30 % of the random runs where the cuts come so fast
that a whole excursion can go unmeasured.

Three soak runs in QEMU (`test/qemu/soak.py --minutes 6`, seeds 1 to 3) had 88 power
cuts and 38 broker crashes. In about half of the crashes the broker also lost its data.
At the end the receiver had all 1071 readings and 49 events, none altered, and every
alert was raised and cleared in turn.

## Licence

MIT, see [LICENSE](LICENSE). The firmware links ESP-IDF, `espressif/mqtt` and
`espressif/onewire_bus` (Apache-2.0). The receiver uses paho-mqtt (EPL-2.0 or
EDL-1.0). The native tests use Unity (MIT).
