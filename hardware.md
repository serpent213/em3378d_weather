# EM3378D / FanJu color weather station — hardware notes

Findings about the console as shipped, then the wiring of the replacement at
the end.

Identified from the unit in hand, board photos (`photos/mainboard.jpg`, `photos/mainboard_back.jpg`, `photos/display_test.jpg`, and the FCC internal photos of the W4 sibling in `photos/emax_w4_internals.pdf`), the Lierda module manuals in `lierda_lsd4wf-2md05106/`, and a live session on the module’s AP (`LivingSmart` / `11.11.11.254`).

## Identity

| | |
|---|---|
| Front brand | FanJu (color LCD console) |
| OEM | Fuzhou Emax Electronic |
| PCB silkscreen | `EM3378D MAIN VER:1.3 2017.10.26` (also read as `EM33780` on the solder side) |
| Family | Cheap 433 MHz indoor/outdoor thermo-hygro console with Wi-Fi “cloud” and a multi-day forecast display |
| Related Emax models | EM3371 / LivingSense / WeatherSense generation; later EM3378 rebrands exist as Tuya devices and are a different stack |

The console is a **2017 Emax Wi-Fi station**, not Tuya and not ESP-based.

## What the display shows

Color segmented LCD (not a framebuffer). Fixed widgets:

- Indoor temperature / humidity (house icon, orange on the test pattern)
- Outdoor temperature / humidity (remote-sensor icon, blue)
- “Feels like”
- Wind rose and wind speed
- Current-condition pictograms
- Five-day forecast strip
- Wi-Fi / signal, time, min/max

There is **no anemometer, rain gauge, or other mechanical sensor** on this hardware. Wind rose, 5-day strip, and the rich forecast art are **cloud-fed**. Indoor/outdoor digits work with Wi-Fi unplugged.

### Forecast-panel segments

Each forecast panel carries every weather segment at all times; the console
picks which to drive. Unlit segments are **not invisible** — they ghost through
in dim purple against the backlight, clearly enough to photograph. Reading a
panel is therefore a judgement about brightness, not about presence, and a first
glance at any panel looks as though sun, cloud, lightning, rain, snow and hail
are all showing at once. This is the single thing most likely to mislead someone
decoding the icon table from photographs.

The segment groups are independently addressable:

    small cloud · sun · big cloud left · big cloud right · lightning bolt
    drop rows · flake rows · filled-blob rows · wave rows

Cloud count is a two-step ladder rather than a counter: the two big clouds light
together, and the small cloud adds a third. Fog is the wave rows, which occupy
the same area as rain and snow — hence codes that look similar in a small
photograph but are unrelated. Combination artwork (rain + hail, rain + snow,
snow + hail) simply drives two precipitation groups at once.

So the artwork *is* one bit per segment. The `52/31` condition byte is not that
bitmap, though — it indexes a table of segment combinations. See protocol.md,
"52/31 condition codes".

## Block diagram

```
                    analog indoor T/H ──► bigger/smaller COB (ADC)
433 MHz OOK sensor ──► CMT2210LC DATA ──► COB GPIO
                                              │
                         both COBs ───────────┼──► zebra-strip color LCD
                                              │
                         bigger COB UART ─────┴──► Lierda LSD4WF-2MD05106
                                                        │
                                                        ▼
                                          UDP CONNECT.EMAXLIFE.NET:10000
```

Working assumption (both blobs drive the glass):

- **Smaller COB** — on-board analog sensors, 433 DATA, local LCD content (indoor/outdoor digits, local icons).
- **Bigger COB** — UART to the Wi-Fi module, cloud protocol, LCD content that comes from the network (forecast strip, wind rose, time sync). I2C test points land on this blob.

Not proven by a firmware dump; consistent with the routing (I2C vias → large blob; `TX`/`RX` next to the Lierda; `DATA` next to the 433 front-end).

## PCB (solder side)

Labeled test points and connectors:

| Marking | Role |
|---|---|
| `TX`, `RX` | UART between main electronics and Lierda (9600 8N1 on the live module) |
| `SDA`, `SCK`, `VDD`, `GND2`, `RES2` | I2C-style cluster; traces go to the **bigger COB**. No discrete I2C sensor on the board. Likely MCU/factory pins, or the MCU↔LCD-ASIC link if the large blob is a driver. |
| `PA0`–`PA5` | MCU-style GPIO/ADC breakouts. Indoor analog sensors route toward this side of the board. |
| `DATA`, `ANT` | CMT2210LC digital data out, and 433 MHz antenna (perimeter wire) |
| `LED` | Front-panel LED flying leads |
| `CONT` | Flex to the front (buttons / extra LCD interconnect on this revision) |
| `Y1`, `Y2` | Crystals (`Y4` unpopulated) |
| `RES1`, `TES1`, `TES2` | Reset / factory test |
| `EC1`–`EC6` | Bulk caps; `EC1` sits next to the Wi-Fi module for TX current pulses |
| `GND1`, `GND2` | Ground test points |

Through-hole analog sensor at the top-left of the solder side (vented/white package). Discrete analog, not a digital TH module.

## PCB (component side)

- Full-width **LCD zebra / heat-seal** along the top edge — raw glass, very high SEG/COM count.
- **Two epoxy COB blobs**, both with traces into the glass. No readable markings.
- **Lierda module** on the left (antenna meander on the module itself).
- **CMT2210LC** (CMOSTEK / HopeRF) — SOP-8 standalone 315/433.92 MHz **OOK receiver**. No SPI in normal use. Demodulated bitstream on a single **DATA** pin.
- Analog front-end on the right (`Q3`–`Q5`, resistor network) — indoor T/H (and possibly a crude analog pressure node). No BMP/BME/SPL/HP MEMS package.
- Small ICs (`U5`, etc.) — regulator / analog support; not identified as a barometer.
- Silkscreen: `EM3378D MAIN VER:1.3 2017.10.26`.

## 433 MHz outdoor path

- Receiver: **CMT2210LC**, digital OOK output.
- Frequency: 433.92 MHz class (antenna labeled `ANT`).
- The MCU times pulses on `DATA`. No packet radio, no SPI radio.

Outdoor probes in the FanJu FJ3378 / 74 / 79C / 65 / 89 group use a documented OOK PWM framing (Johan / Chaos Geordend):

- Sync 1000/1000 µs, head 600/7900, `0` = 600/1900, `1` = 600/3800, tail 600/16000
- 4×SYNC + HEAD + 40 data bits + TAIL
- Burst of six frames about every 80 s
- LFSR checksum (seed `0xC`, feedback `0x9`)
- Rolling ID after a battery change; **no pairing**. Same-channel neighbors can show up.

`rtl_433` protocol 215 (“Emax W6”) is a **different**, professional FSK family. Do not assume it decodes this probe.

## Wi-Fi module — Lierda LSD4WF-2MD05106

| | |
|---|---|
| Maker | Lierda Science & Technology |
| FCC ID | `N8NLSD4WF2MD05106` |
| Package | 32.8 × 23.1 × 3.2 mm stamp-hole, onboard PCB antenna |
| SoC | “M3 core, up to 166 MHz” (not an ESP8266/ESP32) |
| Staff | AT+ command set, STA / AP / STA+AP, QJoine, web + OTA upgrade |
| Serial modem role | Transparent UART ↔ TCP/UDP client or server |
| Logic / power | 3.3 V (3.0–3.6 V). Quiescent ~15–26 mA, TX peak ~160–200 mA |
| Typical host pins | USART TX/RX, `nLink` (Wi-Fi up), `nReady` (booted), `nReload` (factory), `nReset` |
| Console-side `nLink` | **Active-low in this installation**: GPIO11 low made the Wi-Fi icon solid with four bars; high made it blink |
| STA MAC (sticker / UI) | `00:95:69:EA:21:BA` (Lierda OUI `00:95:69`) |
| AP MAC (UI) | `00:95:69:EA:21:BB` |
| Web UI | `lwHTTPd/lwIP`, “Web Version V1.00_50006”, “Powered by Lierda Co.,LTD” |
| HTTP | Port 80 only (AP mode). Basic auth `admin` / `admin`. Pages are GB2312/`utf-8` `.shtml` |

Menu (Chinese UI, English filenames):

1. `status_cn.shtml` — system info  
2. `select_cn.shtml` — AP / STA / AP+STA  
3. `wireless_cn.shtml` — STA (SSID, WPA, DHCP)  
4. `wirepoint_cn.shtml` — AP (`LivingSmart`, `11.11.11.254`, DHCP server)  
5. `port_cn.shtml` — UART + **network pipe** (this is the cloud endpoint)  
6. `account_cn.shtml` — HTTP password  
7. `update_cn.shtml` — `.bin` upload to `fileupload.cgi`  
8. `restart_cn.shtml` / `reset_cn.shtml` — module reboot / factory reset  

Live **pipe** settings (AP session):

| Parameter | Value |
|---|---|
| UART | **9600 8N1**, no RTS/CTS (`NFC`) |
| Protocol | **UDP client** |
| Port | **10000** |
| Server | **`CONNECT.EMAXLIFE.NET`** |
| TCP timeout field | 300 (unused in UDP) |
| Wi-Fi mode when inspected | AP, SSID `LivingSmart` |
| Stored STA SSID | the household SSID (WPA2-PSK). Cipher **saved as TKIP**; UI also offers **AES**. |
| STA IPv4 | DHCP (was `0.0.0.0` in AP mode) |
| DNS default in the form | `114.114.114.114` |

`CONNECT.EMAXLIFE.NET` and `app.emaxlife.net` both resolve to **`47.52.149.125`**. Phone app family: **WeatherSense** / **LivingSense** (Emax), not Smart Life.

The HTML UART dropdown defaults to 115200; the **runtime JS variables** are 9600. STA credentials and UART/cloud settings are stored in the module. Whether a *changed* server hostname survives a power cycle on *this* unit was not tested. A sibling EM3371 write-up claimed the report server can revert after reset.

There is a `.bin` upload page. There is **no** public OEM firmware for this blob. A generic Lierda image would replace the UART-bridge behavior the console depends on.

The module did **not** associate with a current FRITZ!Box 2.4 GHz SSID using WPA2-PSK+AES (modern mixed WPA2/WPA3 and/or PMF / MLO-unified beacons). TKIP-only leftover config is one failure mode; PMF/WPA3 transition is another. The radio is frozen at 2017-era 802.11b/g/n.

## Cloud / UART protocol

The Lierda chip does not parse weather. It is a **byte pipe**: MCU UART TX becomes UDP payload to `:10000`; UDP replies are written to MCU UART RX. See [`protocol.md`](protocol.md) for the live captures, framing/checksum rules, decoded current/forecast fields, and known request/reply pairs.

Emax LivingSense-class framing (EM3371 documented by Kalamłacki and [matjon/em3371-controller](https://github.com/matjon/em3371-controller); Newentor Q9 seen on the same `emaxlife.net:10000` cloud):

- Delimiters `<` (`0x3c`) … `>` (`0x3e`)
- EM3371 used proto byte `0x01`; a Q9 capture on this cloud was proto **`0x02`** (`aa 3c 57 02 …`)
- Function codes on the older dialect include ping (`0x00`/`0x01`), sensor payload (`0x01` + 0x39 bytes), set time (`0x80`), poll (`0x90`)
- Sensor payload (EM3371): indoor + CH1–CH3 remote T/H (min/max), battery/lost bits, pressure, local forecast enum

This console has a richer LCD than EM3371. Its protocol has now been captured on this unit: it shares the broad framing family but uses different current, forecast, sensor-upload, poll, and status functions. Do not use the EM3371 field layout as a drop-in decoder.

In AP mode the module does not appear to open a data port; only HTTP/80 was open. Measurement packets are a STA-mode behavior.

## Power

Console: wall adapter and/or batteries; product line often includes a USB charge port (5 V present on some revisions). Outdoor probe: 2×AA. Wi-Fi module is 3.3 V from the main board (`EC1` nearby).

## The replacement

The Lierda module comes off with hot air. Its footprint (`WIFI MODEL`) stays
empty; the bridge board is wired to five of its pads and to a 5 V pick-off, and
sits in the free space of the case. `photos/esp32_connection.jpg` shows the
pads labelled, `photos/esp_mounted_with_bmp.jpg` the finished install.

| Console | nanoESP32-C6 | Note |
|---|---|---|
| module pad `UART RXD` (console TX) | GPIO4 | 9600 8N1, 3.3 V logic |
| module pad `UART TXD` (console RX) | GPIO5 | |
| module pad `nReady` | GPIO10 | driven low once the firmware is up |
| module pad `nLink` | GPIO11 | driven low when Wi-Fi is up; makes the icon solid |
| module pad `GND` | GND | |
| `EC6` positive terminal, 5 V | `5V` | the board regulates its own 3.3 V; the module's 3.3 V pad is left unused |

The pad names are the Lierda manual's; the photo shows which five of the
footprint's pads they are on this board.

The BMP388 is a CJMCU-388 breakout on the ESP's 3.3 V, with SDA on GPIO6 and
SCL on GPIO7. The firmware finds it at `0x76` or `0x77`, or runs without it.

The ESP's own USB-C port remains reachable with the case open, which is how the
board was flashed and provisioned; afterwards updates go over MQTT
([firmware.md](firmware.md), "OTA").

## Open questions

- Exact split of work between the two COBs (assumption above, not proven).
- Whether I2C is idle MCU pins or a live MCU↔LCD-driver bus (a passive sniff decides this).
- Whether any analog node is a pressure sensor, or forecast is cloud-only.
- Remaining binary field meanings listed in [`protocol.md`](protocol.md).
- Persistence of a non-default `net_setting_ip` across mains loss on this firmware.
