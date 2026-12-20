# Bridge firmware

Notes for [`firmware/standalone`](firmware/standalone), the ESP32-C6 firmware
that replaces the console's Lierda Wi-Fi module. See the [README](README.md)
for what the project is, [hardware.md](hardware.md) for the wiring, and
[protocol.md](protocol.md) for the wire format it implements.

It answers the console's UART protocol in place of the Emax cloud, takes weather
from Home Assistant over MQTT, and publishes the console's own sensor readings
back through MQTT discovery.

## What you need

- An ESP32-C6 board. The one used here is a nanoESP32-C6 (MuseLab), chosen for
  its size and its two USB-C ports. Any ESP32-C6 board works if the pin
  assignments in the [wiring table](hardware.md#the-replacement) are adjusted:
  the firmware expects a WS2812 on GPIO8 and the BOOT button on GPIO9, which
  is the common layout.
- ESP-IDF 6.1. The firmware is built with 6.1.1 (6.0.2 until December 2026;
  a board flashed back then keeps its 6.0.2 bootloader, since OTA replaces
  only the app, and ESP-IDF keeps newer apps compatible with older
  bootloaders). The managed components it pulls in are listed in
  [`main/idf_component.yml`](firmware/standalone/main/idf_component.yml) and
  resolve to `cjson 1.7.19`, `led_strip 3.0.3`, `mqtt 1.1.0`, and
  `network_provisioning 1.2.4`.
- An MQTT broker on the LAN, reachable without TLS. Home Assistant's Mosquitto
  add-on is the obvious one.
- Home Assistant with the MQTT integration, and a weather entity to take the
  forecast from.
- Optionally a BMP388 breakout for a barometer.

## Build and flash

With ESP-IDF exported in the shell:

```sh
cd firmware/standalone
idf.py build
idf.py -p /dev/cu.usbmodem101 flash
```

The image is `build/em3378d_bridge.bin`.

Log output goes to UART0 and is mirrored to the USB Serial/JTAG port, so
`idf.py monitor` on the USB port shows it. Opening that port asserts DTR/RTS
and resets the board, so `monitor` restarts the firmware rather than attaching
to a running one. That matters when chasing a fault that takes a while to
reappear.

The same USB port also accepts two debugging commands, `dump` (print the RAM
ring of every UART, AT, pin and state event) and `tx <hex bytes>` (inject a
frame toward the console), and prints a summary line every ten seconds. Once
the board is mounted, the same information is available over MQTT; see
[Debugging over MQTT](#debugging-over-mqtt). This is
useful while bringing a console up and noise afterwards; `idf.py menuconfig`,
"EM3378D bridge", turns it off.

Once the board is mounted inside the console, prefer [OTA](#ota) over USB.

## Provisioning

Everything the bridge needs to know about its surroundings is set once, over
BLE, at provisioning time: the Wi-Fi credentials, the MQTT broker, the NTP
server, and the time zone.

On a device with no stored Wi-Fi credentials the firmware starts the
provisioning manager and advertises as `EM3378D_xxxxxx`, where the suffix is
the last three bytes of the station MAC. Security scheme 1, proof of possession
`em3378d`. The Espressif Provisioning app handles the normal case and only
needs the SSID and password; everything else then stays at its default:

| Setting | Default |
|---|---|
| MQTT broker | `ha.fritz.box`, port 1883, no authentication |
| NTP server | `pool.ntp.org` |
| Time zone | `CET-1CEST,M3.5.0,M10.5.0/3` (a POSIX TZ string) |

To change any of them, use the `custom-data` endpoint, which takes any subset
of:

```json
{"host":"ha.fritz.box","port":1883,"username":"","password":"",
 "ntp":"fritz.box","tz":"CET-1CEST,M3.5.0,M10.5.0/3"}
```

Omitted keys keep their current value; an empty `host`, `ntp` or `tz` is
rejected. The tool for this ships with the `network_provisioning` component
rather than with ESP-IDF, so it appears under `managed_components` after the
first build:

```console
$ python managed_components/espressif__network_provisioning/tool/esp_prov/esp_prov.py \
      --transport ble --service_name EM3378D_A1B2C3 --sec_ver 1 --pop em3378d \
      --ssid <ssid> --passphrase <passphrase> \
      --custom_data '{"host":"ha.fritz.box","ntp":"fritz.box"}'
```

The time zone matters more than it looks: the console has no clock source of
its own and shows whatever local time the bridge stamps into the weather
packets. Pointing NTP at the router keeps the "nothing leaves the LAN" promise;
the default goes to the public pool.

### What persists, and where

| | |
|---|---|
| Wi-Fi SSID and passphrase | `esp_wifi`'s own NVS namespace, written by the provisioning manager |
| `mqtt_host`, `mqtt_port`, `mqtt_user`, `mqtt_pass`, `ntp_host`, `tz` | NVS namespace `weather` |

Nothing else survives a reboot. The forecast and the decoded sensor readings
are held in RAM, which is why the console shows a blank forecast until Home
Assistant republishes to the retained `em3378d/forecast` topic.

### Changing the settings later

Publish the same JSON the provisioning endpoint takes to `em3378d/config`:

    mosquitto_pub -h ha -t em3378d/config -r \
        -m '{"host":"ha.lan.reactor.de","ntp":"mushroom.lan.reactor.de"}'

Any subset of `host`, `port`, `username`, `password`, `ntp`, `tz`; omitted keys
keep their current value. Both paths share one parser, so what the provisioning
endpoint accepts is exactly what this accepts.

**The change is on trial until it reaches a broker.** The previous settings are
kept alongside the new ones, a trial flag is set, and the board reboots into
them. Only a successful MQTT connect clears the flag. If none arrives within
120 seconds the old settings go back and the board reboots again -- the same
shape as the OTA rollback above, and for the same reason: a broker that turns
out to be unreachable would otherwise strand the board in the one state where
it cannot be told anything. If the backup itself cannot be read, the namespace
is erased so the compile-time defaults apply, rather than rebooting into
settings already known to fail.

Publish it **retained**, as with OTA; the firmware clears the retained copy
before acting, while the old broker is still the one it is talking to.

Outcomes appear on `em3378d/config/status`: `accepted, restarting` then
`confirmed`, or `invalid`, `unchanged`, `payload too long`, `write failed`.

**This is not an access control boundary.** Anyone who can publish here can
already publish to `em3378d/ota` and run arbitrary code on the board. Restrict
both at the broker -- see the note under [OTA](#ota).

The fallback is still a factory reset: hold the ESP's BOOT button for five
seconds while the firmware is running, which clears both the Wi-Fi credentials
and the `weather` namespace and reboots into provisioning. With the board
mounted inside the console that means opening the case. Note that OTA alone
does not help: an update preserves NVS, by design, which is why the config
topic exists.

## MQTT

| Topic | Direction | Content |
|---|---|---|
| `em3378d/forecast` | in, retained | current weather and five-day forecast, see below |
| `em3378d/state` | out | station sensors, BMP388 readings, Wi-Fi RSSI, once per sensor upload (about once a minute) |
| `em3378d/status` | out, retained | `online`/`offline` availability, with a last-will |
| `em3378d/ota` | in, retained | image URL, see [OTA](#ota) |
| `em3378d/ota/status` | out | OTA progress and outcome |
| `em3378d/config` | in, retained | settings change, see [Changing the settings later](#changing-the-settings-later) |
| `em3378d/config/status` | out | outcome of a settings change |
| `em3378d/debug` | in, not retained | debugging command, see [Debugging over MQTT](#debugging-over-mqtt) |
| `em3378d/debug/status`, `em3378d/debug/log` | out | answers to debugging commands only |
| `homeassistant/sensor/em3378d/...`, `homeassistant/binary_sensor/em3378d/...` | out, retained | MQTT discovery documents |

### The forecast payload

The bridge holds exactly one weather document and serves the console from it.
Home Assistant publishes it to `em3378d/forecast`, **retained**, so that the
broker re-delivers it whenever the bridge reconnects. The board draws its power
from the console, a power cycle of the console reboots it, and a forecast that
was not retained is simply gone.

The document is one JSON object:

```json
{
  "condition": "partlycloudy",
  "temperature_c": 20.6,
  "humidity_pct": 46,
  "dew_point_c": 8.9,
  "feels_like_c": 17.8,
  "pressure_hpa": 1022.0,
  "wind_speed_kmh": 14.0,
  "wind_direction_deg": 119,
  "forecast": [
    {"condition": "sunny",        "precipitation_probability": 0,  "temperature_c": 35.6, "low_temperature_c": 15.0},
    {"condition": "partlycloudy", "precipitation_probability": 0,  "temperature_c": 33.9, "low_temperature_c": 17.8},
    {"condition": "cloudy",       "precipitation_probability": 10, "temperature_c": 25.0, "low_temperature_c": 15.0},
    {"condition": "rainy",        "precipitation_probability": 60, "temperature_c": 18.9, "low_temperature_c": 12.8},
    {"condition": "cloudy",       "precipitation_probability": 30, "temperature_c": 21.7, "low_temperature_c": 10.6}
  ]
}
```

| Key | Goes to | Notes |
|---|---|---|
| `temperature_c`, `humidity_pct`, `dew_point_c` | `52/30` | carried in the packet but not displayed by the console; send the temperature twice if the source has no dew point |
| `feels_like_c` | `52/30` | displayed |
| `pressure_hpa` | `52/30` | displayed, tenths resolution; Home Assistant reports it reduced to sea level |
| `wind_speed_kmh`, `wind_direction_deg` | `52/30` | displayed; the direction is rounded to a 16-point compass label |
| `condition` | nowhere | the console has no current-condition icon; the big pictogram is `forecast[0]` |
| `forecast[0..4]` | `52/31` | today first. `temperature_c` is the day's high, `low_temperature_c` its low |
| `forecast[].condition` | icon | a Home Assistant condition string, mapped by the table below |
| `forecast[].precipitation_probability` | percent | displayed on the future panels |
| `forecast[].condition_code` | icon | optional; a raw LCD code (`0x00`..`0x20`) that overrides the mapped one. Only `tools/icon_sweep.py` uses it |

Every key except `condition_code` is required and the document is accepted or
rejected as a whole. A rejected document is logged as "invalid forecast payload
ignored" and the previous one stays in force. The array may be longer than
five entries; only the first five are used.

The condition mapping (`CONDITION_CODES` in `weather_bridge.c`):

| Home Assistant | LCD code | Artwork |
|---|---|---|
| `sunny`, `clear-night` | `0x00` | sun. The panel has no night artwork |
| `partlycloudy` | `0x04` | sun and two clouds |
| `cloudy`, `exceptional` | `0x0a` | three clouds, no sun |
| `rainy` | `0x0c` | light rain |
| `pouring` | `0x0d` | heavy rain |
| `lightning`, `lightning-rainy` | `0x10` | bolt and rain; there is no dry-lightning icon |
| `snowy` | `0x14` | heavy snow |
| `snowy-rainy` | `0x1a` | flakes and drops |
| `hail` | `0x18` | hail |
| `fog` | `0x1c` | fog |
| `windy`, `windy-variant` | `0x20` | clouds and wind swirl |
| anything else | `0x0a` | cloudy, as the least assertive fallback |

The full code table, including the entries no Home Assistant condition reaches,
is in protocol.md under "52/31 condition codes".

### Producing it from Home Assistant

An automation of this shape publishes a valid document from a weather entity.
Replace `weather.home` with yours. Home Assistant reports weather attributes in
the unit system it is configured for; with metric units they are already in
°C, hPa and km/h. `dew_point` and `apparent_temperature` are optional
attributes that not every weather integration provides, hence the fallbacks.

```yaml
alias: EM3378D forecast
triggers:
  - trigger: time_pattern
    minutes: "/15"
  - trigger: homeassistant
    event: start
actions:
  - action: weather.get_forecasts
    target:
      entity_id: weather.home
    data:
      type: daily
    response_variable: forecasts
  - action: mqtt.publish
    data:
      topic: em3378d/forecast
      retain: true
      payload: >-
        {% set w = states.weather.home %}
        {% set ns = namespace(days=[]) %}
        {% for d in forecasts["weather.home"].forecast[:5] %}
          {% set ns.days = ns.days + [{
            "condition": d.condition,
            "precipitation_probability": d.precipitation_probability | default(0),
            "temperature_c": d.temperature,
            "low_temperature_c": d.templow
          }] %}
        {% endfor %}
        {{ {
          "condition": w.state,
          "temperature_c": w.attributes.temperature,
          "humidity_pct": w.attributes.humidity,
          "dew_point_c": w.attributes.dew_point | default(w.attributes.temperature),
          "feels_like_c": w.attributes.apparent_temperature | default(w.attributes.temperature),
          "pressure_hpa": w.attributes.pressure,
          "wind_speed_kmh": w.attributes.wind_speed,
          "wind_direction_deg": w.attributes.wind_bearing,
          "forecast": ns.days
        } | to_json }}
```

The console asks for current conditions and the forecast once an hour, and
takes whatever the bridge holds at that moment. A fresh document is not pushed
to the console; it is picked up at the next request.

### What comes back

`em3378d/state` carries one JSON object per sensor upload:

```json
{
  "indoor_temperature_c": 26.9, "indoor_humidity_pct": 28,
  "channel_1_temperature_c": 18.4, "channel_1_humidity_pct": 40, "channel_1_stale": false,
  "channel_2_temperature_c": null, "channel_2_humidity_pct": null, "channel_2_stale": null,
  "channel_3_temperature_c": null, "channel_3_humidity_pct": null, "channel_3_stale": null,
  "backup_battery_low": true,
  "wireless_status": 252, "power_status": 1,
  "wifi_rssi_dbm": -69,
  "bmp388_temperature_c": 27.4, "bmp388_pressure_hpa": 1002.6
}
```

A channel the console is not hearing is published as `null` rather than left
out. A missing key would render to an empty string in Home Assistant, which the
MQTT sensor ignores, so the entity would sit at its last reading for as long as
the sensor stayed silent. `null` renders as `None` and becomes *unknown*.

`channel_N_stale` is the console's own early warning: it has not heard the
sensor for an hour and will drop the reading after another. `backup_battery_low`
is the console's AA-cell indicator. Both come from the two status bytes
described in protocol.md under "53/30", which are also published raw because
one bit of `power_status` and the per-channel remote low-battery indication are
still unidentified.

The discovery documents create, under one device "Emax weather station":

| Entity | Class | From |
|---|---|---|
| Indoor temperature, Indoor humidity | sensor | the console's wired sensor |
| Channel 1..3 temperature, Channel 1..3 humidity | sensor | the 433 MHz probes |
| Channel 1..3 signal lost | binary_sensor, problem | `channel_N_stale` |
| Backup battery low | binary_sensor, battery | `backup_battery_low` |
| Wi-Fi signal strength | sensor | the bridge's own RSSI |
| BMP388 temperature, BMP388 pressure | sensor | only when a BMP388 was found at boot |

## Optional BMP388

The sensor uses I2C on GPIO6 (SDA) and GPIO7 (SCL) with the ESP's internal
pull-ups. At startup the firmware checks addresses `0x76` and `0x77` once. If
neither responds with a BMP388 chip ID, barometer support stays disabled until
the next boot.

The BMP388 measures station pressure and goes only to Home Assistant. The
console displays the pressure from the forecast document, which Home Assistant
reports reduced to sea level; feeding it the raw BMP388 value would read
several hPa low against every other barometer in the house.

## Status LED

One WS2812 on GPIO8. Two things share it: the console-link indication, which
flickers with UART traffic, and OTA, which takes the LED for the duration of an
update so a long transfer shows its phase rather than the flicker.

### Console link

| Colour | Meaning |
|---|---|
| white | booting, before the UART is up |
| orange | waiting for the console to confirm `+++`, or a retry frame that could not be answered |
| blue | bytes arriving from the console, and the AT-command state |
| teal | a frame was answered: ping, handshake or a sensor upload |
| green | transparent data mode entered |

Blue is worth reading carefully: it is set both on entering AT-command mode and
on *every* received chunk, so it is normal to see it flicker constantly against
teal. Steady blue with no teal means bytes are arriving and nothing is being
answered, a stalled handshake rather than a healthy link.

### OTA

| Colour | Meaning |
|---|---|
| magenta, alternating bright and dim | fetching the image; each step is one ranged chunk |
| yellow | image received, verifying and activating |
| green (bright) | written; rebooting into it in one second |
| red, five seconds | update failed; the LED then returns to the console indication |

The alternation during a fetch is deliberate: on a weak link a chunk can take a
long time, and a static colour cannot be told apart from a hung board.

## Debugging over MQTT

For a board inside the console, where the USB port cannot be reached. Publish a
command to `em3378d/debug`, **not** retained:

    mosquitto_sub -h ha -t 'em3378d/debug/#' -v &
    mosquitto_pub -h ha -t em3378d/debug -m status

| Command | Effect |
|---|---|
| `status` | one JSON document on `em3378d/debug/status` |
| `dump` | the event log on `em3378d/debug/log`, in messages of up to 3.5 kB |
| `tx <hex bytes>` | inject bytes toward the console, as on USB |
| `module-reset [ms]` | act out a module restart: nReady and nLink high for `ms` (default 80, the same as on `AT+Z`), then low again |
| `restart` | reboot the bridge |

Anything else is answered with the list of commands. Replies other than the
status document go to `em3378d/debug/log`.

Nothing is published unasked: there is no timer and no mode to leave switched
on. For a series, poll from the host:

    while sleep 60; do mosquitto_pub -h ha -t em3378d/debug -m status; done

A retained command is cleared and not run, since it would run again on every
reconnect and `restart` would loop.

The status document holds the firmware version, uptime and reset reason
(`power-on`, `brownout`, `software`, `panic`, a watchdog, ...); the UART state
(`data`, `wait_a`, `at`); bytes and chunks received, bytes sent, and the
seconds since the last byte, the last frame and the last sensor upload
(`null` for never); a count of each frame type the console sent; the number of
`+++` escapes and AT lines, and the last AT line; the levels the bridge drives
on nReady and nLink; whether Wi-Fi is up, its RSSI, and whether a forecast
document has arrived; free and minimum free heap; and the event-log totals.
The counters are kept from boot whether or not anyone asks.

`dump` sends two sections. The first 64 events after boot are kept apart from
the 256-event ring, because steady console traffic wraps the ring within
minutes and the boot sequence is usually what matters. RX and TX chunks that
are entirely printable, AT traffic and `+++`, are shown as quoted strings
with CR and LF escaped; binary frames as hex. The USB `dump` prints events the
same way.

Remember that an OTA reboots the bridge but not the console: right after an
update, `status` and `dump` show what a console that has been running all
along is doing.

## OTA

Publish an image URL to `em3378d/ota`:

    python3 -m http.server 8099        # in firmware/standalone/build
    mosquitto_pub -h ha -t em3378d/ota -r \
        -m "http://192.168.1.10:8099/em3378d_bridge.bin"

Publish it **retained**. The board may be mid-reboot when the command is sent,
and a retained message is delivered when it resubscribes; the firmware clears
the retained copy as soon as it acts on one, so it cannot loop.

Progress and the outcome appear on `em3378d/ota/status`.

**Anyone who can publish to that topic can flash this board.** The image
travels over plain HTTP and is not signed. The firmware checks the incoming
image's ESP-IDF project name against its own before writing it, which stops an
unrelated image but is not a security measure. The trust boundary is the MQTT
broker: on a LAN where that is a concern, give the broker credentials (the
`username` and `password` provisioning keys) and an ACL on `em3378d/ota`.

The image is fetched in ranged requests rather than as one stream, because a
single continuous 1.7 MB GET does not survive a weak link. At about -88 dBm it
aborted mid-transfer with errno 113 while the MQTT socket timed out underneath
it, three attempts running, and the board then thrashed on and off the broker
for minutes.

Signal strength is the thing that decides whether this works at all. Moving the
console improved it from -88 dBm to -69 dBm, and the same update then completed
in 31 seconds:

    10:01:34  fetching        10:02:05  fetching 100%
    10:01:44  fetching 30%    10:02:05  verifying
    10:01:53  fetching 60%    10:02:06  written, restarting
    10:02:02  fetching 90%    10:02:12  confirmed

Do not mount the board behind a link it cannot be updated over.

A freshly written image boots in `PENDING_VERIFY` and is confirmed only once it
reaches the MQTT broker. An image that boots but cannot be talked to rolls back
to the previous one at the next restart, so the board cannot be stranded by an
update that cannot itself be updated.

### Which build is running

`confirmed` says an image booted, not which one. The discovery documents carry
the running build's identity as the device's `sw_version`, so Home Assistant
shows it on the device page:

    v1.1.0 (Dec 20 2026, IDF v6.1.1)

ESP-IDF fills the `version` field of the app descriptor from `git describe`:
the release tag for a tagged commit, the tag plus commits since and the short
hash otherwise (`v1.1.0-2-g1a2b3c4`), suffixed `-dirty` for a build from a
dirty tree. Releases are listed in [CHANGELOG.md](CHANGELOG.md). The descriptor
also carries the compile date and the IDF version, and sits at a fixed offset
near the start of the image, which is why the OTA path can read the incoming
image's copy before writing any of it.

## Host-side tests

The protocol library in `lib/` is plain C with no ESP-IDF dependency, and the
capture proxy's line parser has a Python test. From the repository root:

```sh
make test
```
