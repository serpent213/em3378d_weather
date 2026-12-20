# EM3378D console UART protocol

This document records what has been observed while replacing the original
Lierda `LSD4WF-2MD05106` Wi-Fi/UDP bridge with a nanoESP32-C6. It is a working
reverse-engineering specification for this particular FanJu / Emax EM3378D
console.

The most important distinction is between:

- **Observed** — captured from this console or queried from the original Emax
  UDP endpoint.
- **Decoded** — the field meaning is supported by a visible display change or
  by values that consistently match their encoding.
- **Hypothesis** — a useful working name, but not proven.

Do not assume that the related EM3371 protocol is identical. The framing is
related, but this console uses different functions and richer downlink data.

## Physical interface

The original Lierda module is a transparent UART-to-UDP bridge. Weather
protocol packets are not interpreted by the module.

| Signal | nanoESP32-C6 | Direction at ESP32 | Observed behavior |
|---|---:|---|---|
| Console TX / module RX | GPIO4 | input | UART data from console |
| Console RX / module TX | GPIO5 | output | AT and server replies to console |
| `nReady` | GPIO10 | output | low means the replacement module is ready |
| `nLink` | GPIO11 | output | **low makes the console Wi-Fi icon solid** |
| Board RGB LED | GPIO8 | output | replacement-firmware diagnostics only |

UART settings are **9600 baud, 8 data bits, no parity, 1 stop bit, no flow
control**.

The Lierda manual describes `nLink` as high when connected. The console-side
behavior in this installation is effectively active-low: GPIO11 low produces a
solid Wi-Fi icon with four bars; high makes it blink. The bars are local console
state or animation, not a signal-strength value received from the cloud.

## Two layers on the same UART

The console uses the UART in two modes:

1. Lierda/USR-style text commands configure the serial/network bridge.
2. Transparent mode carries opaque Emax binary packets between the console and
   `CONNECT.EMAXLIFE.NET:10000` over UDP.

The replacement must emulate both layers. AT setup and the binary server
protocol are separate state machines; a successful Wi-Fi icon does not prove
that the binary server handshake completed.

## Cloud backend: device UDP and app HTTPS

The device-facing UDP service and the WeatherSense app API are hosted on the
same backend. On 2026-08-14, both `connect.emaxlife.net:10000` and
`app.emaxlife.net` resolved to `47.52.149.125`.

The third-party Home Assistant integration
[ar-cyber/emax_weather](https://github.com/ar-cyber/emax_weather) implements the
app-facing HTTPS API at `https://app.emaxlife.net/V1.0`:

```text
POST /account/login
GET  /weather/devData/getRealtime
GET  /weather/devData/getRecord
GET  /weather/getBindedDevice
```

It hashes the password as MD5 of `password + "emax@pwd123"`, then supplies the
returned token in the `emaxToken` header. An authorized read-only query of the
account bound to this console confirmed that the API returns the exact UART MAC
and identifies the device as backend type 87.

The bound-device record contains country, city, latitude/longitude, named time
zone, UTC offset, and DST state saved during provisioning. This proves that the
backend knows the console's forecast location from account/device metadata, not
from current IP geolocation.

The realtime response is a second view of the UART data:

| App API field | UART/backend relationship |
|---|---|
| `sensorDatas`, type 1 | `53/30` temperature blocks, retained in Fahrenheit |
| `sensorDatas`, type 2 | `53/30` humidity blocks |
| channels 0..3 | indoor plus the three RF channels, including missing sentinels |
| `powerStatus` | `53/30` payload offset 45 |
| `wirelessStatus` | `53/30` payload offset 46; observed `207 = 0xcf` for channel 3 |
| `atmos` | current backend pressure; matched `52/30` pressure exactly |
| `weatherStatus` | upstream current-condition code; translation to the LCD code described under `52/31` |

For example, API indoor `80.4 °F, 35%` matched raw `53/30` bytes
`a8 06 23`, and channel-3 `88.3 °F, 25%` matched `f7 06 19`. The history API
contains hourly snapshots of these decoded uploads.

The API always adds empty channel-99 placeholders for pressure, wind, rainfall,
noise, light, and UV, even though this device only supplies pressure. The
integration's comments that channels 1..3 should be ignored are therefore a bug
for this EM3378D, not evidence of a different UART channel layout. The
integration still has no tests or captured API fixtures and should be treated as
rough reference code rather than an authoritative decoder.

As of the same date, the HTTPS certificate was expired and the integration
disabled TLS verification. The code is therefore useful as reverse-engineering
reference, not suitable to adopt unchanged for credentials or production use.

## Lierda AT command mode

### Entering command mode

Observed exchange:

```text
console  -> +++
module   -> a
console  -> a
module   -> +ok\r\n\r\n
```

The console may retry `+++`. Replies with only one CR/LF pair caused unreliable
cold starts; the observed-compatible form used by the replacement is
`\r\n\r\n`.

### Cold-start command sequence

A representative cold start contained two configuration passes before
`AT+Z`:

```text
AT+WSSSID
AT+WMODE
AT+WSMAC
AT+NETP=UDP,CLIENT,10000,connect.emaxlife.net
AT+WMODE=STA
AT+ENTM

+++ / a handshake again

AT+WSSSID
AT+WMODE
AT+WSMAC
AT+NETP=UDP,CLIENT,10000,connect.emaxlife.net
AT+WMODE=STA
AT+ENTM
AT+Z
```

The number of passes is not a protocol invariant. The emulator must accept
commands whenever they arrive and must not depend on this order.

### Replies currently known to satisfy the console

| Command | Replacement reply |
|---|---|
| `AT`, `AT+` | `+ok\r\n\r\n` |
| `AT+WSSSID` | `+ok=<SSID>\r\n\r\n` |
| `AT+WMODE` | `+ok=STA\r\n\r\n` |
| `AT+WSMAC`, `AT+MAC` | `+ok=<station MAC, 12 hex digits>\r\n\r\n` |
| `AT+NETP` | `+ok=UDP,CLIENT,10000,CONNECT.EMAXLIFE.NET\r\n\r\n` |
| `AT+UART` | `+ok=9600,8,1,NONE,NFC\r\n\r\n` |
| `AT+WSLK` | `+ok=Linked\r\n\r\n` or `+ok=Disconnected\r\n\r\n` |
| `AT+WSLQ`, `AT+WSLQ?` | `+ok=<0..100 from RSSI>\r\n\r\n` |
| `AT+WANN` | `+ok=DHCP,<ip>,<netmask>,<gateway>\r\n\r\n` |
| `AT+VER` | `+ok=V1.00_50006\r\n\r\n` |
| set commands / unknown commands | `+ok\r\n\r\n` |
| `AT+ENTM` | `+ok\r\n\r\n` |
| `AT+Z` | `+ok\r\n\r\n`, then emulate module reset/association |

The bridge answers the SSID, MAC and address queries with its own values; the
capture rig answers with the original module's MAC, because the cloud keys its
replies to it. Whether the console does anything with these replies beyond
possibly displaying them is not known.

Only the cold-start subset above has been observed from the console. `WSLK`,
`WSLQ`, `WANN`, `VER`, and `UART` are compatible stubs implemented defensively;
their exact use by this console is unconfirmed. In particular, the `WSLQ`
reply is local AT emulation and must not be confused with the binary `0x57`
exchange.

`AT+ENTM` cannot immediately force transparent mode in the emulator: the
console can continue with another command-mode pass and `AT+Z`. `AT+Z` is the
reliable observed transition to transparent data mode. A binary start byte
while in AT mode is also evidence that the console has moved on.

## Binary framing

Every packet captured for this unit uses:

```text
offset  size  meaning
0       1     0xaa
1       1     0x3c ('<')
2       1     0x57 ('W')
3       1     protocol version 0x01
4       6     station identity / original module STA MAC
10      1     function
11      1     subtype
12..    n     function-specific fields and payload
-4      1     checksum
-3      1     high byte of the full pre-checksum sum
-2      1     0xcc
-1      1     0x3e ('>')
```

The station identity is the original Lierda STA MAC:

```text
00 95 69 ea 21 ba
```

That is the MAC of the unit this was captured from and appears in every hex
dump in this document; another console carries another. Server replies echo
the first ten request bytes, including that identity, and so does the bridge,
which is why it needs no knowledge of the value.

### Cloud location selection

No captured console request contains coordinates, a city name, or another
obvious location value. It does contain the original module MAC in every
frame. Tests against the original endpoint also showed session behavior keyed
to that MAC: requests sent from different UDP source sockets with the same MAC
shared reply/session state, while a test MAC received no reply.

The companion-app setup flow binds a device to an account and then asks for a
location. Depending on the app/version, it obtains the phone location or lets
the user choose a nearby city. This is described by the
[Bresser WeatherSense manual](https://www.bresser.com/media/35/5e/05/1644322743/Manual_7001040_WIFI-4Cast_de-en-fr_BRESSER_v112020a.pdf?ts=1644322743)
and the [Emax W4 manual](https://usermanual.wiki/Fuzhou-Emax-Electronic/W4).

An authorized app-API query confirmed that the account's bound-device record
for this exact MAC stores country, city, coordinates, named time zone, UTC
offset, and DST state. The model is therefore confirmed:

```text
phone location / selected city -> cloud account + device binding
station MAC in UDP request      -> cloud location lookup -> weather reply
```

Public-IP geolocation could still be used as an initial setup default or
fallback, but it is not needed after binding. Probes made with the original MAC
receive weather for the location associated with that device in the cloud.

UART reads are not packet boundaries. Several packets may arrive in one read,
or one packet may be split across reads. A receiver must parse delimiters and
validate the packet rather than treating each UART read as a frame.

### Checksum

The two check bytes are the 16-bit sum of every byte before them, low byte
first:

```text
sum      = sum(all bytes from offset 0 through the byte before the checksum)
checksum = sum modulo 256
sum_high = (sum >> 8) modulo 256
```

`CC` and `3E` are not included.

Examples, for a frame from a console using the replacement's identity
`58 8c 81 30 32 10`:

```text
C -> S  aa 3c 57 01 58 8c 81 30 32 10 01 01 01 00 00 00 18 03 cc 3e
```

The 16 bytes before the checksum sum to `0x318`: checksum `18`, sum_high `03`.

**The low byte was first misread** as `(1 + sum(bytes 10 .. checksum - 1))
modulo 256`, and every capture agreed with that reading, because every capture
carried the original module's identity `00 95 69 ea 21 ba`. Its header bytes
`0..9` sum to `0x401`, whose low byte supplies exactly the "1". The misreading
surfaced on 2026-12-20: the console, cold-started with no backup cells, asked
the replacement for its MAC (`AT+WSMAC`), took it as its new identity, and the
bridge rejected every frame it sent from then on as invalid. A console keeps
the identity it read until it loses power, so this stayed hidden for as long as
it had been running since the original module.

In the completed 5-day-21-hour MITM run, all 55,204 transmitted and received
cloud datagrams had the documented delimiters, version, station identity,
payload length, checksum, and `sum_high`. Together, `checksum` and `sum_high`
are sufficient to construct packets with dynamic timestamps and weather values.

## Observed functions and exact packets

| Function | Direction | Length | What it is |
|---|---|---|---|
| `01/01` | C → S, reply | 20 | ping / initial acknowledgement |
| `EE/F8`, `EE/FC`..`EE/FF` | C → S | 20 | retry family; the server replays its last response |
| `02/02` | C → S, reply | 20 | early session handshake |
| `20/00` | S → C | 20 | server-origin trigger; never needed |
| `52/30` | C → S, reply | 20 / 54 | current conditions and clock |
| `52/31` | C → S, reply | 20 / 63 | five-day forecast |
| `53/30` | C → S, reply | 70 / 22 | station sensor upload, answered `OK` |
| `57/00` | C → S, reply | 20 | status exchange; the first five replies are `21/01`..`25/00` |
| `00/00` | C → S, reply | 20 | poll |

Arrows are from the point of view of the console. `C -> S` is console to
server; `S -> C` is server to console. The original Lierda module simply
transported these bytes.

### `01/01`: ping / initial acknowledgement

Observed request and original-server-compatible reply:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 01 01 01 00 00 00 04 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 01 01 01 01 00 00 05 04 cc 3e
```

The reply changes offset 13 from `00` to `01` and updates the checksum.

### `EE/F8`, `EE/FC`, `EE/FD`, `EE/FE`, `EE/FF`: response retry family

Example console packets:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba ee f8 00 00 00 00 e7 05 cc 3e
C -> S  aa 3c 57 01 00 95 69 ea 21 ba ee fd 00 00 00 00 ec 05 cc 3e
C -> S  aa 3c 57 01 00 95 69 ea 21 ba ee ff 00 00 00 00 ee 05 cc 3e
```

A completed 5-day-21-hour MITM capture contained 2,119 packets from this family:
628 `EE/F8`, 200 `EE/FC`, 242 `EE/FD`, 75 `EE/FE`, and 974 `EE/FF`. The original
endpoint answered 2,110 of them; every answer was a byte-for-byte copy of its
immediately preceding datagram. The remaining nine received no UDP response,
consistent with the loss also observed for ordinary requests. Replayed response
types included `01/01`, `00/00`, `52/30`, `52/31`, `53/30`, and `57/00`.
Requests could arrive in bursts; the longest was 15 consecutive `EE/FF`
requests replaying one `52/31` response.

This establishes the server action: retain the last response and replay it for
any observed member of this family. All five subtypes replayed several response
functions, so the low byte does not select a response type. Its actual meaning
and the reason the console requests a retry remain unknown. These packets occur
during otherwise successful traffic and are not terminal errors. The related
`EE/F9` packet was observed after invalid experimental session replies but has
not yet been captured against the original endpoint.

### `02/02`: early session handshake

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 02 02 01 00 00 00 06 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 02 02 00 00 00 00 05 04 cc 3e
```

The response was learned from the original endpoint. It changes offset 12 from
`01` to `00` and updates the checksum.

This is a request/reply operation, not proof of a mandatory global stage
number. An earlier emulator revision blocked the UART task for 25 seconds after
replying. The console continued retrying during that sleep, creating a backlog
and an unstable cold-start loop. The handler is now immediate and repeatable.

### `20/00`: server-origin poll or update trigger

```text
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 20 00 00 00 00 00 21 04 cc 3e
```

This packet contains no timestamp. “Time query” was an early working name, but
the more accurate description is an opaque server-origin trigger. When it was
injected in one successful live session, the console followed it with `52/30`
and `52/31` requests. During the earlier blocking cold-start experiment it was
instead followed by `EE/FF` and another `02/02`.

In a controlled session, the original endpoint did **not** emit `20/00` during
37 seconds after answering `02/02`, nor while answering the complete `57/00`
sequence. Its real trigger and cadence remain unknown. There is no evidence for
a required 25-second timeout or a fixed ordering relationship with `02/02`.

### `52/30`: current conditions and clock

The console sends:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 52 30 01 00 00 00 84 04 cc 3e
```

A fresh reply queried from the original endpoint on 2026-08-14 was:

```text
aa 3c 57 01 00 95 69 ea 21 ba
52 30 00 00 22 00
81 0e 1a 08 0e 00 1b 27
36 06 2e 64 05 04 06 ec 27 8c 00 a6 04
ff ff ff ff 05 00 07 00 46 00 ff 64 00
7d 0e cc 3e
```

For long `52` responses, offsets 14..15 are a little-endian payload length:
`22 00` = 34 bytes.

Decoded payload fields:

| Payload offset | Bytes | Meaning | Confidence |
|---:|---|---|---|
| 0 | `81 0e` | unknown session/location field | unknown |
| 2..7 | `1a 08 0e 00 1b 27` | 2026-08-14 00:27:39 | decoded |
| 8..9 | `36 06` | cloud current temperature = 20.6 °C | high; not directly displayed |
| 10 | `2e` | cloud humidity = 46% | high; not directly displayed |
| 11..12 | `64 05` | cloud dew point = 8.9 °C | high; not directly displayed |
| 13..14 | `04 06` | feels-like temperature = 17.8 °C | confirmed from display |
| 15..16 | `ec 27` | pressure, LE / 10 = **1022.0 hPa** | decoded from display |
| 17..18 | `8c 00` | wind speed, LE / 10 = 14.0 km/h | confirmed from display |
| 19..20 | `a6 04` | wind direction, LE / 10 = 119.0° | confirmed from display |
| 21..33 | remaining bytes | other current conditions and unavailable sentinels | unknown |

The three current-condition temperatures use the same inherited encoding as
sensor uploads and forecast temperatures:

```text
fahrenheit = raw / 10 - 90
celsius = (fahrenheit - 32) * 5 / 9
```

Offsets 11..12 are identified as dew point because they agree with the value
calculated independently from offsets 8..10. For example, two hourly packets
decoded as follows:

| Display time | Temperature | Humidity | Dew point | Feels like | Pressure | Wind |
|---|---:|---:|---:|---:|---:|---|
| 03:03 CEST | 17.8 °C | 59% | 9.4 °C | 15.6 °C | 1021.0 hPa | 10.0 km/h, 100.0° (E) |
| 13:43 CEST | 30.6 °C | 27% | 9.4 °C | 27.8 °C | 1018.0 hPa | 14.0 km/h, 160.0° (SSE) |

The console does not display the cloud temperature, humidity, or dew point; its
temperature/humidity areas show local sensors instead. It does display the
cloud feels-like value. Two visual comparisons confirmed feels-like, pressure,
wind speed, and wind direction. Direction is rounded to the normal 16-point
compass label: 100° displays as E and 160° as SSE.

Offsets 21..33 are partly dynamic. Across 144 distinct responses in the
completed 5-day-21-hour capture they were:

| Payload offsets | Interpretation | Observed values |
|---:|---|---|
| 21..24 | two unavailable 16-bit fields | always `ff ff ff ff` |
| 25..26 | unknown little-endian field | `2`, `3`, `4`, `5`, `7`..`12` |
| 27..28 | unknown little-endian field | `2`, `3`, `4`, `5`, `7`, `9`, `10`, `11`, `13`, `14` |
| 29..30 | unknown little-endian field | 77 distinct values from `0` through `149` |
| 31 | unavailable/unknown byte | always `ff` |
| 32..33 | unknown little-endian field | `71`, `78`, `81`, or `100` |

None of these fields yet has a reliable correlation with a displayed value.

The current-response timestamp is what sets the console clock. A manually
injected fresh current response restored both time and pressure. An old-dated
response can be ignored silently by the console.

During the completed 5-day-21-hour original-server capture, the console
continued to request `52/30` close to the top of every hour and normally
requested `52/31` about five seconds later. The server never needed to initiate
an update with `20/00`.

The bridge encodes this layout from the Home Assistant document
(`em3378d_encode_current_weather`); the undecoded offsets 0..1 and 21..33 are
sent as captured here.

### `52/31`: five-day forecast

The corresponding request is:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 52 31 01 00 00 00 85 04 cc 3e
```

A fresh original-endpoint reply from 2026-08-14 was:

```text
aa 3c 57 01 00 95 69 ea 21 ba
52 31 00 00 2b 00
81 0e 1a 08 0e 00 1b 28
00 00 ff 44 07 d2 05
06 00 ff 26 07 04 06
08 00 ff 86 06 d2 05
0a 1e ff 18 06 aa 05
0a 00 ff 4a 06 82 05
4c 0f cc 3e
```

`2b 00` is a 43-byte payload. Its first eight bytes have the same unknown
two-byte prefix and six-byte timestamp as `52/30`. The remaining 35 bytes form
five records of seven bytes each:

```text
byte 0      condition/icon code
byte 1      precipitation probability in percent
byte 2      unknown; 0xff in all five slots of 146 distinct responses
bytes 3..4  daily high temperature, inherited Fahrenheit-offset encoding
bytes 5..6  daily low temperature, inherited Fahrenheit-offset encoding
```

The captured high/low pairs decode as:

| Day slot | High | Low | Leading bytes |
|---:|---:|---:|---|
| Today | 35.6 °C | 15.0 °C | `00 00 ff` |
| +1 day | 33.9 °C | 17.8 °C | `06 00 ff` |
| +2 days | 25.0 °C | 15.0 °C | `08 00 ff` |
| +3 days | 18.9 °C | 12.8 °C | `0a 1e ff` |
| +4 days | 21.7 °C | 10.6 °C | `0a 00 ff` |

The four future rows round exactly to the eight high/low values observed on the
display at 03:03 CEST. A second observation at 13:43 CEST also matched all eight
visible high/low values exactly, confirming both the record order and encoding.

The W4 manual names 20 display conditions, in this order:

```text
Sunny          Mostly sunny   Partly cloudy  Mostly cloudy  Cloudy
Patchy Rain    Mostly Rain    Showers        Heavy Rain     Thunder Rain
Rain and Hail  Hail           Snow and Hail  Patchy Snow    Mostly Snow
Snow shower    Heavy Snow     Rain and Snow  Foggy or Haze  Windy
```

Visual comparisons currently characterize five icon values:

| Code | Interpretation | Evidence |
|---:|---|---|
| `00` | Sunny | Today panel at 03:03 CEST |
| `06` | Mostly cloudy | simultaneous app `weatherStatus = 28`, UART Today code `06`, and three-cloud Today animation |
| `08` | cloud-family condition, likely Partly cloudy | Today at 13:43 showed sun and two clouds, while +1 day showed sun and three clouds |
| `0a` | Cloudy | future panels at 03:03 and 13:43 showed clouds without sun |
| `0b` | rain/showers-family condition | Today and +1 day showed the same light-rain symbol while both records contained `0b 28 ff`; the simultaneous app API reported `weatherStatus = 11` |

The same code can render differently in the large animated Today panel and the
smaller future panels, so cloud counts alone are not sufficient. However, an
authorized app-API query provided a simultaneous upstream condition code:
`weatherStatus = 28` while the `52/31` Today record was `06` and the display
showed its three-cloud animation. Code 28 is the legacy Yahoo Weather condition
for Mostly cloudy (day), establishing that the backend translates upstream
condition 28 to LCD code `06`. There is not yet enough evidence to extrapolate
the other mappings from their numeric order.

Byte 1 has taken decimal values 0, 10, 20, 30, 40, and 50. At 21:00 CEST on
2026-08-15, the first two records were:

```text
Today  0b 28 ff 86 06 04 06
+1 day 0b 28 ff 72 06 aa 05
```

The display showed 40% rain for Today and the same light-rain symbol for Today
and +1 day. This confirms that byte 1 is precipitation probability in percent;
the identical `0b` values also identify the displayed rain-family condition.
A read-only app-API query at 21:06 CEST simultaneously returned
`weatherStatus = 11`, linking that upstream condition to LCD code `0b`.

Injecting this fresh forecast caused the station to accept and display plausible
forecast data, then immediately upload `53/30`. An older response dated the
previous day was silently ignored.

### `52/31` condition codes

Byte 0 of each forecast record selects console artwork. The full range was
mapped on 2026-09-11 by injecting chosen codes rather than waiting for weather:
the firmware is the server, so `tools/icon_sweep.py` puts four codes on the four
future panels per run, with each panel's high temperature set to its own code so
a photograph carries its own labels. Eight runs covered `0x00`-`0x1f`, and a
spread of `0x20`/`0x40`/`0x80`/`0xff` found the upper bound.

Read this table as *future-panel* rendering. The large Today panel draws several
of these codes differently and was pinned to `0x00` throughout as a control.

| Code | Segments lit | Reading |
|---|---|---|
| `00`, `02` | sun | Sunny |
| `01`, `03` | sun + small cloud | Mostly sunny — but see the caveat below |
| `04`-`07` | sun + two big clouds | Mostly cloudy; `06` independently confirmed by app `weatherStatus = 28` |
| `08`, `09` | sun + small cloud + two big clouds | heavier cloud, sun still lit |
| `0a` | three clouds, sun off | Cloudy; matches app `weatherStatus = 26` family |
| `0b` | two big clouds + a few drops | Patchy Rain; app `weatherStatus = 11` |
| `0c` | drops, upper rows | rain |
| `0d`, `0e` | drops, all rows | Heavy Rain |
| `0f` | drops, lower rows | rain |
| `10`, `11` | bolt + drops, all rows | Thunder Rain |
| `12` | flakes, upper rows | snow |
| `13` | flakes, upper and middle rows | snow |
| `14`, `15` | flakes, all rows | Heavy Snow |
| `16` | flakes, lower rows | snow |
| `17`, `18` | filled blobs | Hail |
| `19` | blobs + drops | Rain and Hail |
| `1a` | flakes + drops | Rain and Snow |
| `1b` | blobs + flakes | Snow and Hail |
| `1c`-`1f` | wave segments | Foggy or Haze |
| `20` | clouds + wind swirl | Windy |
| `> 20` | sun + small cloud | console default for an unmapped code |

All twenty conditions the W4 manual names are therefore reachable, and `0x20` is
the last valid code: `0x40`, `0x80` and `0xff` all render the same default.

The code is **not** a segment bitmap. Its low bits looked promising at first --
bit 0 was set only on the one known rain code and bit 1 only on codes drawn
without a sun -- but the full sweep contradicts that: `00`/`02` and `01`/`03`
collapse across bit 1 while `0a`/`0b` differ across it, and `08`/`09` collapse
across bit 0 while `12`/`13` differ. It is a lookup table into artwork that is
itself built from independent segments, which is why partial bit patterns keep
appearing without ever completing.

Duplicate entries are common and are not evidence of unmapped codes: `0x02`
renders as bare sun, which differs from the unmapped default, so it is a real
table entry that happens to duplicate `0x00`. The same argument covers every
other duplicate in the table.

**Caveat on `01` and `03`.** These are the only codes whose artwork coincides
with the default for unmapped values, so this method cannot distinguish "mapped
to Mostly sunny" from "unmapped, falling through". It makes no practical
difference -- either way the code produces sun + one cloud -- but the table size
above is an upper bound for that reason. Rendering `0x01` on the Today panel and
comparing it against an out-of-range code there would settle it, since that
panel has richer artwork and is more likely to separate the two.

#### The large Today panel

The big pictogram is driven by the **day-0 record of `52/31`**, not by `52/30`.
Two independent observations: the sweep pinned day 0 to `0x00` and the panel
showed a bare sun through all eight runs, and on 2026-09-12 it rendered `0x04`
(sun + two big clouds) while current conditions were fog. There is therefore no
separate current-condition icon on this console -- the "current conditions"
pictogram named in hardware.md *is* today's forecast.

That panel **animates**, alternating between segment groups -- observed cycling
between the small cloud and the two big clouds while displaying `0x04`. This
retroactively explains the earlier note that `0x08` showed "sun and two clouds"
on Today while the future panels render it as three: that reading was a snapshot
of one animation phase. Single photographs of the Today panel are not reliable
evidence of a code's artwork, which is why the icon sweep used the future panels
throughout.

No current-condition code is sent at all. `em3378d_current_weather_t` has no
such field, and no condition byte has been located among the undecoded `52/30`
offsets 21..33. The bridge firmware accordingly ignores the top-level
`condition` in its MQTT input and maps only the per-day values.

Positional variants (`0c`/`0d`/`0f`, `12`-`16`) are distinct icons, not
animation frames. Run 3 was photographed twice seconds apart and the same
segments were lit in both; only the exposure differed. The future panels do not
appear to animate at all.

### `53/30`: station sensor upload

The console emitted `53/30` immediately after accepting fresh current/forecast
data. A complete 50-byte payload captured after the automatic `52` exchange
was:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba
        53 30 01 00 32 00
        01 0e 1a 08 0e 00 1b 28
        00 a8 06 1c a8 06 20 a3 06 1b 0f 06 28 13 06 28 0f 06 28
        ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff
        01 fc ff ff ff
        38 1e cc 3e
```

The leading payload bytes include the same date/time representation: this
packet contains `2026-08-14 00:27:40`. Its 50-byte payload matches the first 50
bytes of the older EM3371 sensor layout documented by
[matjon/em3371-controller](https://github.com/matjon/em3371-controller/blob/main/Documentation/device_protocol.md):

| Payload offset | Size | Meaning |
|---:|---:|---|
| 0 | 1 | protocol/version-like value (`01`) |
| 1 | 1 | timezone-like value (`0e`) |
| 2..7 | 6 | year, month, day, hour, minute, second |
| 8 | 1 | hourly-weather-refresh status (`00` normally, briefly `01`) |
| 9..17 | 9 | indoor current, maximum, and minimum temperature/humidity |
| 18..26 | 9 | remote channel 1 current, maximum, and minimum temperature/humidity |
| 27..35 | 9 | remote channel 2; all `ff` when absent |
| 36..44 | 9 | remote channel 3; all `ff` when absent |
| 45 | 1 | `powerStatus`; observed API and UART value `01` |
| 46 | 1 | `wirelessStatus`; remote-presence/status bit field |
| 47..48 | 2 | local pressure in hPa, little-endian, or `ff ff` if unavailable |
| 49 | 1 | local forecast value, or `ff` if unavailable |

Each nine-byte sensor block consists of three three-byte readings: current,
maximum, then minimum. A reading is a little-endian raw temperature followed
by humidity percent. The inherited temperature conversion is:

```text
fahrenheit = raw / 10 - 90
celsius = (fahrenheit - 32) * 5 / 9
```

That conversion gives plausible values for this capture:

| Source | Current | Maximum | Minimum |
|---|---|---|---|
| Indoor | 26.9 °C, 28% | 26.9 °C, 32% | 26.6 °C, 27% |
| Remote channel 1 | 18.4 °C, 40% | 18.6 °C, 40% | 18.4 °C, 40% |
| Remote channels 2 and 3 | unavailable | unavailable | unavailable |

At the start of the first long-running MITM capture, eleven consecutive uploads
had all 27 remote-channel bytes set to `ff`. Thus no remote channel was being
uploaded, regardless of which channel the display was manually showing. A
controlled display switch from channel 2 to channel 3 produced no additional
UART or cloud frame; the uploads before and after it retained the same absent
remote-channel blocks. Display channel selection therefore appears to be local
state rather than an uploaded setting.

Later RF observations and the app API map payload offset 46 to the backend's
`wirelessStatus` and to channel presence:

| Live remote-channel blocks | Observed offset 46 values |
|---|---|
| none | `ff` |
| channel 1 only | `fe`, `fc` |
| channel 2 only | `fb`, `f3` |
| channel 3 only | `cf` |
| channels 1 and 3 | `ce`, `cc` |

The relevant bit pairs are bits 0..1 for channel 1, 2..3 for channel 2, and
4..5 for channel 3. Combined-channel values compose as expected
(`fe & cf = ce`, `fc & cf = cc`).

**Each pair is a two-stage age counter for that channel**, not a presence flag
with a spare bit:

| Pair | Meaning |
|---|---|
| `00` | a reading was received within the last hour |
| `10` | held — nothing heard for one hour, block still carries the old value |
| `11` | expired — nothing heard for two hours, block reverts to `ff` |

Confirmed across the 16,784 sensor uploads of the 2026-08-14 capture. Channel 3,
whose sensor reported normally throughout, sat at `00` for all 15,458 of its
live samples and never once set its high bit. Channels 1 and 2 each held an
unchanging reading through complete cycles, and in every such run the high bit
flipped exactly once, at sample 118 of 236 — an hour after the channel went
live, with expiry an hour after that:

```text
ch1  live 04:07:41 -> 06:06:31   high bit set 05:07:04
ch1  live 12:09:40 -> 14:07:50   high bit set 13:09:16
ch2  live 07:09:58 -> 09:07:52   high bit set 08:09:25
```

The high bit is therefore a latch, not a per-cycle marker: it is set once when a
reading passes an hour old and stays set until expiry. Watching it over a few
minutes shows nothing, which is how it was briefly and wrongly dismissed.

This is the console's own early warning that it has stopped hearing a sensor,
and it arrives a full hour before the reading disappears. The bridge publishes
it as a "signal lost" binary sensor per channel. Before it did, on 2026-09-11,
two channels stopped being received at about 16:30 and 16:44 and the failure
only became visible at 18:30 and 18:44 when the blocks expired; the `10` state
would have shown it at roughly 17:30.

It is **not** a battery flag. On 2026-09-12 a channel-1 sensor that the console
was itself flagging as low battery sat at `00` throughout, and in the August
capture the same channel toggled its high bit while its battery was healthy.

The clean structural match, app-API values, and absent-channel sentinels make
the temperature/humidity mapping confirmed.

Offset 45 `powerStatus` **bit 0 is the console's own backup-battery flag**: set
when the AA cells are absent or flat, clear when they are healthy. Established
on 2026-09-12 by fitting cells to a console that had never had any, using its
own low-battery indicator as the witness.

| | offset 45 | bit 0 | cells fitted | indicator |
|---|---|---|---|---|
| 2026-08-14 captures | `01` | 1 | no | — |
| 2026-09-12 08:43 | `03` | 1 | no | on |
| 2026-09-12 08:46 | `02` | 0 | yes | off |

Bit 1 is unrelated to the battery: clear in August, set both before and after
the swap. The remaining bits have only ever been observed as zero.

Where the console takes its per-channel remote low-battery indication from is
still unidentified. It is in neither of these two bytes, and the 50-byte upload
has no unaccounted field, so it may not be uploaded at all. This capture has
`ff ff` for uploaded pressure even though the display showed 1022.0 hPa; that
displayed pressure came from the downloaded `52/30` cloud-weather packet. The
API's `atmos` value follows that backend pressure when local uploaded pressure
is unavailable.

Payload offset 8 was `01` in 143 of 8,392 uploads in the completed capture and
`00` in the other 8,249. The `01` value occurred in the first upload after an
hourly `52/30`/`52/31` download, then returned to `00` in the next upload. It
therefore tracks the hourly weather refresh in some way; its exact semantics
remain unknown. It is not a persistent unit or language setting.

The original-server-compatible response is:

```text
S -> C  aa 3c 57 01 00 95 69 ea 21 ba
        53 30 00 00 02 00 4f 4b 20 05 cc 3e
```

The two-byte payload is ASCII `OK`. The console acknowledged this with
`EE/FF`, then continued normal status and sensor traffic. A second sensor
upload arrived about five seconds later.

### `57/00`: session/configuration/status exchange

The console request has byte 12 set:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 57 00 01 00 00 00 59 04 cc 3e
```

Each of the first five identical requests advances a finite reply sequence:

```text
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 21 01 00 01 00 00 24 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 22 01 00 01 00 00 25 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 23 00 00 01 00 00 25 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 24 00 00 01 00 00 26 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 25 00 00 01 00 00 27 04 cc 3e
```

The console acknowledges each with another `57/00` about 180–200 ms later. It
also emits `EE/FF` after the valid `23/00` reply, after which the sequence
continues with `24/00`. After the sequence, the original endpoint replies to
every subsequent request with a steady-state `57/00` whose byte 12 is clear:

```text
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 57 00 00 00 00 00 58 04 cc 3e
```

The startup exchange follows the console's roughly five-second cadence. Once
settled, the console requests steady `57/00` status about once per minute. There
is no need for a response cooldown. Experimental replies with subtype `01` for
functions after `22` provoked repeated `EE/F9` notices.

This is a session/configuration/status exchange; there is **no evidence that it
represents Wi-Fi signal strength**. Functions `21`–`25` affect console behavior.
Standalone packets `21/00`, `22/00`, `23/01`, `24/01`, and `25/01` were all
acknowledged after the initial session, but none changed the displayed unit;
the values appear to be applied as part of the startup exchange.

A subsequent startup test inverted all five values. The console completed the
exchange but did not request `52/30` or `52/31`; it only uploaded `53/30`.
This is strong evidence that `21/01` and `22/01` advertise current and forecast
availability, respectively. The inverted startup values `23/01`–`25/01` also
left the console in Fahrenheit. Restoring the exact original sequence
`21/01, 22/01, 23/00, 24/00, 25/00` returned the console to Celsius. Therefore
at least one of functions `23`–`25` controls the temperature unit or resets a
group of local preferences; the individual function is not yet isolated.

The W4 manual's local settings present temperature, pressure, and wind units in
that order. This makes `23`, `24`, and `25` plausible respective unit-setting
functions, but only the group has been tested and this mapping remains a
hypothesis. The app manual also exposes temperature and pressure unit settings,
so the startup exchange may be synchronizing account/app preferences to the
console. No periodic `57/00` request contains a changing settings payload, and
we have not yet observed a local button change upload a unit setting.

At approximately 17:03 CEST, the console was changed locally from Celsius to
Fahrenheit and from English to German. There was no immediate or additional
UART/cloud exchange: only the normal `00/00`, `57/00`, and scheduled `53/30`
traffic continued. The next sensor upload did not contain a distinguishable
configuration value. Because both settings were changed together, this does not
rule out a field hidden among normal sensor changes, but there is no positive
evidence that either local preference was uploaded.

A second test changed only Fahrenheit back to Celsius, leaving the language in
German. While the settings menu was open, the normal minute-cycle UART traffic
paused for about 83 seconds. On exit it resumed with the ordinary
`00/00 -> 57/00 -> 53/30` sequence. Apart from timestamp and sensor readings,
the first `53/30` payload after the change had the same fields as before. This is
strong evidence that a local temperature-unit change is not uploaded during an
established session.

The same manual distinguishes the local clock alarm from app-configured indoor
and remote-sensor temperature/humidity alarms. It says app alarm settings are
applied when the base next opens Wi-Fi and that an activated alarm is reported
back to the app. Such configuration or alarm events have not occurred in the
capture, so their UART representation is unknown. The W4 LCD inventory contains
no moon-phase field; moon phase in other Emax models should not be assigned to
an unknown W4 payload field without packet or display evidence.

### `00/00`: poll exchange

Observed request and exact original endpoint response:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 00 00 01 00 00 00 02 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 00 00 00 01 00 00 02 04 cc 3e
```

Its purpose is unknown. The response rearranges the two `01` state bytes while
the checksum remains `02`.

In the long-running capture, the steady cycle was:

```text
00/00 request -> response
about 0.5 s
57/00 request -> response
about 5 s
53/30 upload  -> OK
about 55 s, then repeat
```

Two missing UDP replies to `00/00` caused the console to skip the rest of that
minute's cycle and resume normally at the next poll. Two missing replies to
`57/00` caused a `57/00` retry about five seconds later, after which the console
continued with `53/30`. Thus neither loss required a new session.

The completed capture provided a larger loss sample: 33 of 8,422 `00/00`
requests, 35 of 8,429 `57/00` requests, 29 of 8,392 `53/30` uploads, and one
request each for `52/30` and `52/31` received no response. Nine retry-family
requests were also unanswered, for 108 missing replies in total. No late or
unsolicited cloud response appeared, and the console continued without a
serial reconnect or binary-session restart.

## Observed sessions are not required ordering

A verified full cold start with the stable emulator produced:

```text
repeated AT configuration passes
AT+Z
01/01 request -> acknowledgement
EE/FF notice  -> acknowledgement
02/02 request -> 02/02 reply
about 5 s
52/30 request -> current/clock response
about 5 s
52/31 request -> forecast response
53/30 upload  -> OK
```

The display reached solid Wi-Fi with four bars and showed Celsius, time,
current conditions, pressure, and five-day forecast. The firmware did not send
`20/00`, run a delayed task, or manually inject a weather packet. The delays
above are the console's request cadence, not emulator timers.

A later combined console/ESP cold start was captured through the USB-only MITM
firmware and host UDP relay to the original Emax endpoint. USB disappeared and
re-enumerated during the power cycle; after the relay reopened it, the console
completed this real-server exchange:

```text
01/01 -> EE/FF -> 02/02 -> 52/30 -> 52/31 -> 53/30
```

Every request received a server reply, no cloud reply was dropped, and the
display showed solid Wi-Fi with plausible time, current weather, and forecast.
This independently confirms that the sequence above is natural console/server
behavior rather than an artifact of the standalone emulator.

A warm ESP32 reset while the console retained its state instead produced:

```text
57/00 request -> 21/01
57/00 request -> 22/01
57/00 request -> 23/00
EE/FF notice  -> acknowledgement
57/00 request -> 24/00
57/00 request -> 25/00
57/00 request -> steady 57/00
01/01 request -> acknowledgement
57/00 request -> steady 57/00
52/30 request -> current/clock response
52/31 request -> forecast response
53/30 upload  -> OK
EE/FF notice  -> acknowledgement
periodic 57/00 and 53/30 exchanges
occasional 00/00 poll exchanges
```

In that warm-reset capture, the first `52/30` request arrived about five seconds
after the steady session reply and `52/31` about five seconds after that. No
`20/00` packet or manual injection was required in either case.

This is a capture, not a state-machine specification. UDP packets may be lost,
duplicated, delayed, or reordered. The console also repeats AT setup and binary
requests. A robust emulator must make each operation independently repeatable.

## Current firmware limitations

The current firmware completes cold and warm sessions and receives the
console's automatic `52/30`, `52/31`, and `53/30` traffic without a protocol
timer or manual injection. Remaining limitations are:

- The console ignores weather packets whose date is not fresh. The bridge
  stamps them from SNTP and refuses to answer while the clock is unset, so if
  NTP is unreachable at boot the console shows no forecast until it syncs.
- The individual meanings of `21`–`25` are not fully decoded, although the
  original endpoint's complete value sequence restores Celsius and enables
  current/forecast requests.

## Remaining unknowns

- Exact meaning of the low byte in the observed `EE/F8`, `EE/FC`..`EE/FF` retry
  family, plus the semantics of `02/02`, `20/00`, the `21`–`25` session replies,
  `57/00`, and `00/00`.
- Full field layout of `52/30` offsets 21..33 and their missing-value rules.
- Meaning of `52/31` record byte 2, `0xff` in every observed response. The
  condition/icon code table itself is now mapped; see "52/31 condition codes".
- Whether `52/31` codes `01` and `03` are real table entries or unmapped values
  falling through to the default, which shares their artwork on the future panels.
- Meaning of `53/30` `powerStatus` bit 1. Bit 0 is the console backup battery,
  and the `wirelessStatus` pairs are per-channel age counters.
- Where the per-channel remote low-battery indication is carried. It is in
  neither of the two bytes above.
- Whether a valid server may proactively send `52` responses or must first
  provoke the matching requests.
- Whether the console validates only date freshness or additional session data
  in the leading `81 0e` bytes.

## Related material

- [Emax W4 user manual](https://fcc.report/FCC-ID/WEC-W4/3824650.pdf) provides
  the display inventory, local/app settings, alarm behavior, and 20-condition
  weather-icon legend used for visual comparisons.
- [`hardware.md`](hardware.md) documents the board and original Lierda module.
- [`lib/em3378d_protocol.c`](lib/em3378d_protocol.c) is the frame parser and
  encoder, with host tests in `tests/`;
  [`firmware/standalone/main/main.c`](firmware/standalone/main/main.c) is the
  AT emulation and session handling around it.
- [`firmware/mitm/main/main.c`](firmware/mitm/main/main.c) and
  [`tools/emax_proxy.py`](tools/emax_proxy.py) provide transparent USB capture
  and host-side UDP relay to the original endpoint. The early recordings made
  with them are in `captures/`; the long capture the statistics above come from
  was not kept.
- [matjon/em3371-controller](https://github.com/matjon/em3371-controller) is a
  useful reference for the older EM3371/LivingSense family, but it is not a
  perfect protocol match for this color-display EM3378D.
