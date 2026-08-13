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
| `AT+WSSSID` | `+ok=MYNET\r\n\r\n` |
| `AT+WMODE` | `+ok=STA\r\n\r\n` |
| `AT+WSMAC`, `AT+MAC` | `+ok=009569EA21BA\r\n\r\n` |
| `AT+NETP` | `+ok=UDP,CLIENT,10000,CONNECT.EMAXLIFE.NET\r\n\r\n` |
| `AT+UART` | `+ok=9600,8,1,NONE,NFC\r\n\r\n` |
| `AT+WSLK` | `+ok=Linked\r\n\r\n` |
| `AT+WSLQ`, `AT+WSLQ?` | `+ok=100\r\n\r\n` |
| `AT+WANN` | `+ok=DHCP,192.168.213.80,255.255.255.0,192.168.213.1\r\n\r\n` |
| `AT+VER` | `+ok=V1.00_50006\r\n\r\n` |
| set commands / unknown commands | `+ok\r\n\r\n` |
| `AT+ENTM` | `+ok\r\n\r\n` |
| `AT+Z` | `+ok\r\n\r\n`, then emulate module reset/association |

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
-3      1     opaque trailer byte
-2      1     0xcc
-1      1     0x3e ('>')
```

The station identity is the original Lierda STA MAC:

```text
00 95 69 ea 21 ba
```

Server replies echo the first ten request bytes, including that identity.

UART reads are not packet boundaries. Several packets may arrive in one read,
or one packet may be split across reads. A receiver must parse delimiters and
validate the packet rather than treating each UART read as a frame.

### Checksum

The checksum is confirmed for short and long packets:

```text
checksum = (1 + sum(all bytes from offset 10 through the byte before checksum))
           modulo 256
```

Bytes `0..9`, the opaque trailer byte, `CC`, and `3E` are not included.

Examples:

- Ping body `01 01 01 00 00 00`: sum plus one = `04`.
- Status body `57 00 01 00 00 00`: sum plus one = `59`.
- The captured 54-byte current-weather response calculates to `7d`.
- The captured 63-byte forecast response calculates to `4c`.

The following trailer byte was `04` on all 20-byte packets, `05` on the 22-byte
`OK` packet, `0e` on the 54-byte current packet, and `0f` on the 63-byte
forecast packet. It correlates with packet size, but its exact calculation and
meaning are **unknown**.

## Observed functions and exact packets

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

### `EE/FF`: error, reset, or rejected-state notice

Observed console packet:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba ee ff 00 00 00 00 ee 05 cc 3e
```

The original endpoint was observed returning the same canonical `01/01`
acknowledgement shown above. The semantic meaning of `EE/FF` is not decoded. On
the current cold-start path it appears immediately before the console retries
`02/02`, so it is evidence that the attempted progression was not accepted.

### `02/02`: early session handshake

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 02 02 01 00 00 00 06 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 02 02 00 00 00 00 05 04 cc 3e
```

The response was learned from the original endpoint. It changes offset 12 from
`01` to `00` and updates the checksum.

This is a request/reply operation, not proof of a mandatory global stage
number. The current firmware incorrectly treats it as an ordered “stage 2” and
blocks the UART task for 25 seconds after replying. During that block the
console continues retrying, which creates a backlog and an unstable cold-start
loop. That behavior is a firmware defect, not a protocol requirement.

### `20/00`: server-origin poll or update trigger

```text
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 20 00 00 00 00 00 21 04 cc 3e
```

This packet contains no timestamp. “Time query” was an early working name, but
the more accurate description is an opaque server-origin trigger. In a
successful live session it was followed by the console requesting `52/30` and
`52/31`. On the currently broken cold-start path it is followed by `EE/FF` and
another `02/02`.

The original endpoint appeared to send it after a delay in one captured
session. That observation must not be elevated into a required 25-second
timeout or ordering rule.

### `52/30`: current conditions and clock

The console sends a 20-byte request with function/subtype `52/30`. A fresh reply
queried from the original endpoint on 2026-08-14 was:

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
| 8..9 | `36 06` | likely current temperature, signed LE / 100 = 15.90 °C | hypothesis |
| 10 | `2e` | likely humidity = 46% | hypothesis |
| 11..12 | `64 05` | likely feels-like temperature, signed LE / 100 = 13.80 °C | hypothesis |
| 13..14 | `04 06` | current-condition/icon fields | hypothesis |
| 15..16 | `ec 27` | pressure, LE / 10 = **1022.0 hPa** | decoded from display |
| 17..33 | remaining bytes | wind/other current conditions and unavailable sentinels | unknown |

The current-response timestamp is what sets the console clock. A manually
injected fresh current response restored both time and pressure. An old-dated
response can be ignored silently by the console.

The static packet currently compiled into the firmware is based on an older
capture and is not a complete field encoder.

### `52/31`: five-day forecast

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
byte 0      condition/icon field A (hypothesis)
byte 1      condition/icon field B (hypothesis)
byte 2      unknown; 0xff in this capture
bytes 3..4  daily high temperature, signed LE / 100
bytes 5..6  daily low temperature, signed LE / 100
```

The captured high/low pairs decode as:

| Day slot | High | Low | Leading bytes |
|---:|---:|---:|---|
| 1 | 18.60 °C | 14.90 °C | `00 00 ff` |
| 2 | 18.30 °C | 15.40 °C | `06 00 ff` |
| 3 | 16.70 °C | 14.90 °C | `08 00 ff` |
| 4 | 15.60 °C | 14.50 °C | `0a 1e ff` |
| 5 | 16.10 °C | 14.10 °C | `0a 00 ff` |

Injecting this fresh forecast caused the station to accept and display plausible
forecast data, then immediately upload `53/30`. An older response dated the
previous day was silently ignored.

### `53/30`: station sensor upload

The console emitted `53/30` immediately after accepting fresh current/forecast
data. The payload has not yet been decoded. The original-server-compatible
response is:

```text
S -> C  aa 3c 57 01 00 95 69 ea 21 ba
        53 30 00 00 02 00 4f 4b 20 05 cc 3e
```

The two-byte payload is ASCII `OK`. This is the clearest current evidence that
the console accepted a downlink update.

### `57/00` and `21/01`: status exchange

Observed console request and exact original endpoint response:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 57 00 01 00 00 00 59 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 21 01 00 01 00 00 24 04 cc 3e
```

After the response, the console sends the same `57/00` packet again about
170–220 ms later. With no further response to that immediate packet, the next
request arrives roughly five seconds later. Treating every `57/00` identically
created a 180–250 ms response storm and eventually `EE/FF` packets.

The current firmware uses a one-second suppression window to distinguish the
immediate acknowledgement-like echo from the next request. This stabilizes the
exchange, but it is a heuristic. The function is status/keepalive-like; there
is **no evidence that it represents Wi-Fi signal strength**.

### `00/00`: poll exchange

Observed request and exact original endpoint response:

```text
C -> S  aa 3c 57 01 00 95 69 ea 21 ba 00 00 01 00 00 00 02 04 cc 3e
S -> C  aa 3c 57 01 00 95 69 ea 21 ba 00 00 00 01 00 00 02 04 cc 3e
```

Its purpose is unknown. The response rearranges the two `01` state bytes while
the checksum remains `02`.

## Observed sessions are not required ordering

One successful session looked approximately like:

```text
AT configuration / AT+Z
01/01 request -> acknowledgement
EE/FF notice  -> acknowledgement
02/02 request -> 02/02 reply
20/00 server trigger
52/30 request -> current/clock response
52/31 request -> forecast response
53/30 upload  -> OK
periodic 57/00 status exchanges
occasional 00/00 poll exchanges
```

This is a capture, not a state-machine specification. UDP packets may be lost,
duplicated, delayed, or reordered. The console also repeats AT setup and binary
requests. A robust emulator must make each operation independently repeatable.

## Current firmware limitations

The current checkpoint proves that the display can be driven, but is not yet a
stable server emulator:

- The `02/02` handler blocks the only UART parser task for 25 seconds.
- Duplicate `02/02` requests accumulate during that sleep and each later starts
  another sleep.
- `20/00` is tied to that special delay and assumed ordering.
- `52/30` and `52/31` are answered only after matching requests; a stalled
  handshake leaves the icon solid but the clock and forecast empty.
- The weather packets are static captures and can become stale enough for the
  console to ignore them.
- `57/00` suppression is time-based because its immediate second packet is not
  fully understood.

## Remaining unknowns

- Exact semantics of `EE/FF`, `02/02`, `20/00`, `57/00`, `21/01`, and `00/00`.
- Exact rule for the opaque trailer byte before `CC 3E`.
- Full field layout of `52/30`, especially condition, wind, and missing-value
  fields.
- Exact meaning of the first three bytes in each seven-byte forecast record.
- Full `53/30` sensor-upload layout.
- Whether a valid server may proactively send `52` responses or must first
  provoke the matching requests.
- Whether the console validates only date freshness or additional session data
  in the leading `81 0e` bytes.

## Related material

- [`hardware.md`](hardware.md) documents the board and original Lierda module.
- [`firmware/main/main.c`](firmware/main/main.c) is the current ESP32-C6
  replacement implementation and UART logger.
- [matjon/em3371-controller](https://github.com/matjon/em3371-controller) is a
  useful reference for the older EM3371/LivingSense family, but it is not a
  perfect protocol match for this color-display EM3378D.
