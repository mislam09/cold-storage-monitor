# Hardware

The firmware has not been run on a physical ESP32. This page is the wiring it is
written for and the list of checks that are still to be done.

## Parts

- An ESP32 board with 4 MB flash that PlatformIO calls `esp32dev`, for example an
  ESP32-DevKitC. The original ESP32, not S2, S3 or C3.
- One DS18B20 temperature sensor. For a cold room, the version in a steel sleeve.
- One 4.7 kOhm resistor.

## Wiring

```
ESP32 3V3  ----+---------------  DS18B20 VDD (often red)
               |
             4.7 kOhm
               |
ESP32 GPIO4 ---+---------------  DS18B20 DQ  (often yellow or white)

ESP32 GND  --------------------  DS18B20 GND (often black)
```

- Connect all three wires. The firmware does not support parasitic power, where
  VDD is tied to ground.
- One sensor per bus. The firmware addresses the sensor without its serial
  number, so two sensors would answer at once and fail the CRC.
- To use another pin, change `CONFIG_CSM_ONEWIRE_GPIO` with
  `pio run -e esp32 -t menuconfig`. Do not use GPIO 6 to 11 (flash), 1 and 3
  (console), or 0, 2, 12 and 15 (read at start-up).
- Keep the ESP32 outside the cold compartment. Condensation and low temperatures
  are hard on the board; the sensor is made for them.

## First start

```sh
pio run -e esp32 -t upload
pio device monitor
```

Then type on the console:

```
wifi "my network" my-password
broker mqtt://192.168.1.10
restart
```

`status` prints the state of the device, and `help` lists the other commands.

## Bring-up checklist

None of these checks has been done yet.

Sensor

- [ ] `status` shows a `temp_c` that agrees with a reference thermometer, at room
      temperature and in an ice bath.
- [ ] Look at the data line with a logic analyser, using the cable that will be
      installed. Calculated from the UART settings: reset pulse 521 us, write-0
      pulse 78 us, write-1 and read pulses 9 us, sampled 13 us after the start.
      The line must be back above 2.5 V before that sample.
- [ ] Data wire removed: `no_device` and a `sensor_fault` alert. Reconnected: the
      alert clears without a restart.
- [ ] Data wire shorted to ground: `bus_shorted`. Short removed: clears.
- [ ] Sensor power removed and restored between samples: the 85 C start value is
      reported as `power_on_value` and not as a temperature.
- [ ] A day next to the running compressor: note the number of `crc_mismatch`
      readings.

Flash

- [ ] The start-up log shows both logs mounted. Note the mount time with full logs.
- [ ] Pull the plug at least 50 times at random moments while readings are being
      stored. `csm-receiver report` must show no missing number and no conflict.
- [ ] Repeat with a supply that falls slowly, to exercise the brownout detector.

Network

- [ ] Access point off for an hour, then on: the device reconnects by itself and
      the backlog arrives.
- [ ] Wrong password, broker address that does not exist, DHCP server off:
      sampling continues, `missed_samples` stays 0.
- [ ] Weak signal: no restarts, and `ack_timeouts` recovers.
- [ ] A supply that is too weak for Wi-Fi: `reset` shows `brownout`, and after three
      such starts in a row the device measures for ten minutes before it tries
      again. The console still accepts commands.

Long run

- [ ] One week: note `stack_free`, `heap_min_free`, `missed_samples` and every
      restart with its `reset` reason. The stack figures in the README come from
      QEMU without Wi-Fi.
- [ ] Wi-Fi reconnects do not delay a sample. Compare the `up_ms` of readings
      during reconnects with the configured interval.
