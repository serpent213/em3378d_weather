# Bridge firmware

Working notes for [`firmware/standalone`](firmware/standalone), the ESP32-C6
firmware that replaces the console's Lierda Wi-Fi module. See the
[README](README.md) for what the project is and [protocol.md](protocol.md) for
the wire format it implements.

It answers the console's UART protocol in place of the Emax cloud, takes weather
from Home Assistant over MQTT, and publishes the console's own sensor readings
back through MQTT discovery.

## Build and flash

With ESP-IDF exported in the shell:

```sh
cd firmware/standalone
idf.py build
idf.py -p /dev/cu.usbmodem101 flash
```

Opening the serial port asserts DTR/RTS and resets the board, so `idf.py
monitor` restarts the firmware rather than attaching to a running one. That
matters when chasing a fault that takes a while to reappear.

Once the board is mounted inside the console, prefer [OTA](#ota) over USB.

## Provisioning

Wi-Fi credentials and MQTT settings are both set once, over BLE, at
provisioning time.

On a device with no stored Wi-Fi credentials the firmware starts the
provisioning manager and advertises as `EM3378D_xxxxxx`, where the suffix is
the last three bytes of the station MAC. Security scheme 1, proof of possession
`em3378d`. The Espressif Provisioning app handles the normal case and only
needs the SSID and password; MQTT then stays at its built-in default of
`ha.fritz.box:1883` with no authentication.

To set MQTT as well, use the `custom-data` endpoint, which takes any subset of:

```json
{"host":"ha.fritz.box","port":1883,"username":"","password":""}
```

Omitted keys keep their current value, and an empty `host` is rejected. The
tool for this ships with the `network_provisioning` component rather than with
ESP-IDF, so it appears under `managed_components` after the first build:

```console
$ python managed_components/espressif__network_provisioning/tool/esp_prov/esp_prov.py \
      --transport ble --service_name EM3378D_A1B2C3 --sec_ver 1 --pop em3378d \
      --ssid <ssid> --passphrase <passphrase> \
      --custom_data '{"host":"ha.fritz.box","port":1883,"username":"","password":""}'
```

### What persists, and where

| | |
|---|---|
| Wi-Fi SSID and passphrase | `esp_wifi`'s own NVS namespace, written by the provisioning manager |
| `mqtt_host`, `mqtt_port`, `mqtt_user`, `mqtt_pass` | NVS namespace `weather` |

Nothing else survives a reboot. The forecast and the decoded sensor readings
are held in RAM, which is why the console shows a blank forecast until Home
Assistant republishes to the retained `em3378d/forecast` topic.

### Changing the settings later

There is no way to. The `custom-data` endpoint exists only while the
provisioning manager is running, and the manager only runs when no Wi-Fi
credentials are stored — once provisioned, the firmware deinitializes it and
connects directly. `esp_prov.py --reprov` cannot reach a device that is no
longer advertising.

Changing the broker address therefore means a factory reset: hold the ESP's
BOOT button for five seconds while the firmware is running, which clears both
the Wi-Fi credentials and the `weather` namespace and reboots into
provisioning. With the board mounted inside the console that means opening the
case, so it is worth getting the broker right the first time. Note that OTA
does not help here — an update preserves NVS, by design.

## MQTT

- `em3378d/forecast`: retained current weather and five-day forecast from HA
- `em3378d/state`: station sensors, BMP388 readings, and Wi-Fi RSSI
- `em3378d/status`: retained `online`/`offline` availability
- `homeassistant/sensor/em3378d/...`: retained MQTT discovery documents

## Optional BMP388

The sensor uses I2C on GPIO6 (SDA) and GPIO7 (SCL). At startup the firmware
checks addresses `0x76` and `0x77` once. If neither responds with a BMP388 chip
ID, barometer support stays disabled until the next boot.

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
| teal | a frame was answered — ping, handshake or a sensor upload |
| green | transparent data mode entered |

Blue is worth reading carefully: it is set both on entering AT-command mode and
on *every* received chunk, so it is normal to see it flicker constantly against
teal. Steady blue with no teal means bytes are arriving and nothing is being
answered — a stalled handshake rather than a healthy link.

### OTA

| Colour | Meaning |
|---|---|
| magenta, alternating bright and dim | fetching the image; each step is one ranged chunk |
| yellow | image received, verifying and activating |
| green (bright) | written; rebooting into it in one second |
| red, five seconds | update failed; the LED then returns to the console indication |

The alternation during a fetch is deliberate: on a weak link a chunk can take a
long time, and a static colour cannot be told apart from a hung board.

## OTA

Publish an image URL to `em3378d/ota`:

    python3 -m http.server 8099        # wherever the .bin lives
    mosquitto_pub -h ha -t em3378d/ota -r \
        -m "http://192.168.213.36:8099/em3378d-ota.bin"

Publish it **retained**. The board may be mid-reboot when the command is sent,
and a retained message is delivered when it resubscribes; the firmware clears
the retained copy as soon as it acts on one, so it cannot loop.

Progress and the outcome appear on `em3378d/ota/status`.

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
