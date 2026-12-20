# EM3378D (W4) weather station, without the cloud

A 2017 Emax EM3378D/FanJu W4 console, a colour-LCD weather station with 433 MHz
outdoor sensors, with its Wi-Fi module replaced by an ESP32-C6 that speaks the
console's own protocol. Home Assistant supplies the weather; the console's
sensor readings come back out over MQTT. Apart from NTP, which can be pointed
at the router, nothing leaves the LAN.

![The running console, a FanJu-branded EM3378D, showing indoor and outdoor temperature and humidity, a five-day forecast strip, a wind rose, and 1022 hPa from the added barometer](photos/w4_station_running.jpg)

Running on the replacement. Everything on this panel except the console's own
sensor readings arrives over MQTT – the forecast strip, the wind rose, the
clock, and the pressure, which is the added BMP388 reduced to sea level rather
than a figure from a weather service. The bezel says **FanJu**: this hardware
is sold under several names, so the branding is not a reliable way to identify
it, and the checks under [Doing this yourself](#doing-this-yourself) are.

## Why

Two reasons, and either alone would have been enough.

**The original Wi-Fi module could no longer be let onto the network.** The
console shipped with a Lierda LSD4WF-2MD05106, an M3-core serial-to-Wi-Fi
modem from 2017, not an ESP part, whose WPA support a current FRITZ!Box will
not accept. The module is not broken; it is obsolete, and the only way to
readmit it would have been to relax the access point's security for the whole
network. One weather station is not worth that, and the decision not to weaken
the WLAN is what made a replacement necessary.

Without it the panel loses most of what it displays: no forecast, no five-day
strip, no clock sync, no wind rose. Indoor and outdoor temperature keep working,
because those come from the console's own sensors and its 433 MHz receiver
rather than from the network.

**And the cloud was never worth depending on.** The forecast, the condition
artwork and the time all arrived by UDP from `CONNECT.EMAXLIFE.NET:10000`, a
service with no contract, no successor, and every incentive to disappear. The
hardware is fine. The dependency was the problem.

Replacing the module fixes both at once, and the forecast that arrives is
whatever Home Assistant already has, which is better than what the vendor was
sending anyway.

## How it works

```text
433 MHz sensors ──► CMT2210LC ──► console ───┐
                                             │ UART, Emax protocol
BMP388 (added) ─────── I2C ─────► ESP32-C6 ──┤
                                             │ MQTT
                    Home Assistant ◄─────────┘
```

![The ESP32-C6 and the BMP388 breakout mounted in the console case, ribbon running to the vacated WIFI MODEL footprint](photos/esp_mounted_with_bmp.jpg)

The ESP32-C6 sits where the module was and plays two parts: toward the console
it is the Lierda module, answering its AT command set and driving its status
pins; once the console switches to transparent mode it is the Emax server,
answering the binary protocol. The console asks it for current conditions and
a five-day forecast; the bridge answers from whatever Home Assistant last
published. The console uploads its own sensor readings; the bridge decodes
them and publishes them for Home Assistant to record. A BMP388 on the bridge
board adds the barometer the console never had.

That sensor is optional and can simply be left off. The firmware probes for it
once at startup, logs that it is absent, and runs on without it; its two
entities are then never announced to Home Assistant and its two fields never
appear in the state topic. Nothing else depends on it -- the console has no
barometer of its own either, reporting `ff ff` where local pressure would go,
and the pressure on the panel is whatever Home Assistant sends, sensor or no
sensor. What it buys you is a real local measurement to record, and the option
of putting your own reading on the panel in place of a forecast figure. Because
the probe runs only at boot, a sensor added later needs a restart to be seen.

The console itself is not modified. The protocol was worked out from captures
of the original traffic and is answered as the cloud answered it.

## Doing this yourself

You need an ESP32-C6 board, ESP-IDF 6.1, an MQTT broker, Home Assistant, a
soldering iron with hot air for the module, and a console of the same
generation. There are several rebrands of this hardware; the way to tell is to
open it and compare against the [photos](photos/): a `WIFI MODEL` footprint
carrying a Lierda module next to a `CMT2210LC`, and `EM3378D MAIN` on the
silkscreen. Later EM3378 variants are Tuya devices and share nothing but the
case.

Then, in order: [hardware.md](hardware.md) for the wiring, [firmware.md](firmware.md)
for building, provisioning, the MQTT payloads and the Home Assistant side.

**The update path assumes a trusted network.** Firmware is flashed by
publishing an image URL to an MQTT topic, so anyone who can publish to that
topic can flash the board, and the image itself travels over plain HTTP and is
unsigned. The firmware checks the incoming image's ESP-IDF project name, which
catches a wrong URL but is not a security measure – the name lives in the
image, so anything can claim it. The trust boundary is the broker. On a network
where that is not good enough, give the broker credentials and an ACL on
`em3378d/ota`, and see the OTA section of [firmware.md](firmware.md) before
copying this pattern. The same goes for `em3378d/debug`, which can inject
bytes toward the console and reboot the board.

## Status

Working: full session handshake, current-conditions and forecast injection,
sensor upload decoding into MQTT discovery entities, all twenty of the console's
condition icons mapped, the barometer, and firmware updates over MQTT.

Decoded along the way and documented in [protocol.md](protocol.md): the frame
format and checksum, the sensor block layout, the condition-code table, the
console's backup-battery flag, and the per-channel age counters that say when a
remote sensor has stopped being heard, an hour before the reading disappears.
The last two are exposed as binary sensors.

Still unknown: where the console carries its per-channel *remote* low-battery
indication, `powerStatus` bit 1, `52/31` record byte 2, and part of the `52/30`
current-conditions layout.

The panel's pressure now comes from the station's own barometer. The BMP388
measures station pressure, while every other barometer in the house reports it
reduced to sea level, so the raw reading has to be corrected before it can be
displayed alongside them. The correction is a single additive constant, applied
in Home Assistant rather than in firmware so that recalibrating it is a config
reload instead of a flash, and calibrated by comparison against a nearby
official station rather than computed from an altitude – altitude error and the
sensor's own absolute offset are indistinguishable in the output, and only their
sum matters. Raw station pressure remains what gets recorded, so recalibrating
never invalidates stored history.

## Layout

| | |
|---|---|
| [hardware.md](hardware.md) | what is on the board, the module pinout, the LCD segments, and how the replacement is wired in |
| [protocol.md](protocol.md) | the console's UART protocol, frame by frame, with the evidence for each field |
| [firmware.md](firmware.md) | building, flashing, provisioning, the MQTT payloads, the Home Assistant automation, the status LED, and OTA |
| [CHANGELOG.md](CHANGELOG.md) | releases, which are git tags and the version the firmware reports |
| [mitm.md](mitm.md) | the capture rig used to record the original cloud traffic |
| `firmware/standalone` | the bridge firmware |
| `firmware/mitm` | the pass-through firmware used for capture |
| `lib`, `tests`, `Makefile` | protocol encode/decode, with host-side tests (`make test`) |
| `tools` | the capture proxy and the icon-sweep generator |
| `captures` | recordings of the original cloud traffic from the capture rig |

The console's own manual is in `emax_w4_manual.pdf`, and the Lierda module
manuals are in `lierda_lsd4wf-2md05106/`. Board photographs are in `photos/`.

## Licence

Everything here that was made for this project is released under the 0BSD
licence, see [LICENSE](LICENSE). The vendor manuals and FCC filings included
for reference are not covered by it.
