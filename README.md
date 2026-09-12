# EM3378D weather station, without the cloud

A 2017 Emax/FanJu EM3378D console — a colour-LCD weather station with 433 MHz
outdoor sensors — with its Wi-Fi module replaced by an ESP32-C6 that speaks the
console's own protocol. Home Assistant supplies the weather; the console's
sensor readings come back out over MQTT. Nothing leaves the LAN.

## Why

Two reasons, and either alone would have been enough.

**The original Wi-Fi module could no longer be let onto the network.** The
console shipped with a Lierda LSD4WF-2MD05106 — an M3-core serial-to-Wi-Fi
modem from 2017, not an ESP part — whose WPA support the current FRITZ!Box will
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
whatever Home Assistant already has — which is better than what the vendor was
sending anyway.

## How it works

```text
433 MHz sensors ──► CMT2210LC ──► console ──┐
                                            │ UART, Emax protocol
BMP388 (added) ──────── I2C ──────► ESP32-C6 ┤
                                            │ MQTT
                    Home Assistant ◄────────┘
```

The ESP32-C6 sits in the module socket and plays the part the cloud used to.
The console asks it for current conditions and a five-day forecast; the bridge
answers from whatever Home Assistant last published. The console uploads its own
sensor readings; the bridge decodes them and publishes them for Home Assistant
to record. A BMP388 on the bridge board adds the barometer the console never
had.

The console cannot tell the difference. It is not modified, and nothing about
it is patched or emulated — the protocol was worked out from capture and is
answered as specified.

## Status

Working: full session handshake, current-conditions and forecast injection,
sensor upload decoding into MQTT discovery entities, all twenty of the console's
condition icons mapped, the barometer, and firmware updates over MQTT.

Decoded along the way and documented in [protocol.md](protocol.md): the frame
format and checksum, the sensor block layout, the condition-code table, the
console's backup-battery flag, and the per-channel age counters that say when a
remote sensor has stopped being heard — an hour before the reading disappears.

Still unknown: where the console carries its per-channel *remote* low-battery
indication, `powerStatus` bit 1, `52/31` record byte 2, and part of the `52/30`
current-conditions layout.

One deliberate gap: the displayed pressure comes from Home Assistant, which
reports it reduced to sea level. The BMP388 measures station pressure and goes
only to the database. Feeding it to the display needs an altitude correction or
the panel reads about 5 hPa low against every other barometer in the house.

## Layout

| | |
|---|---|
| [hardware.md](hardware.md) | what is on the board: the COBs, the 433 receiver, the module pinout, the LCD segments |
| [protocol.md](protocol.md) | the console's UART protocol, frame by frame, with the evidence for each field |
| [firmware.md](firmware.md) | building, flashing, provisioning, MQTT topics, the status LED, and OTA |
| [mitm.md](mitm.md) | the capture rig used to record the original cloud traffic |
| `firmware/standalone` | the bridge firmware |
| `firmware/mitm` | the pass-through firmware used for capture |
| `lib`, `tests` | protocol encode/decode, with host-side tests |
| `tools` | the capture proxy and the icon-sweep generator |

The console's own manual is in `emax_w4_manual.pdf`, and the Lierda module
manuals are in `lierda_lsd4wf-2md05106/`. Board photographs are in `photos/`.
