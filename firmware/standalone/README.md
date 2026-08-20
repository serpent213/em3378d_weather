# EM3378D replacement firmware

ESP32-C6 firmware replacing the station's Lierda Wi-Fi module. It translates
the documented EM3378D UART protocol, receives weather data from Home Assistant
over MQTT, and publishes the station's local/RF sensor readings through MQTT
discovery.

## Provisioning

On a device without stored Wi-Fi credentials, BLE advertises as
`EM3378D_xxxxxx`. Provision it with the Espressif Provisioning app using proof
of possession `em3378d`. The normal app flow only needs the Wi-Fi SSID and
password; MQTT defaults to `ha.fritz.box:1883` without authentication.

The optional `custom-data` provisioning endpoint accepts:

```json
{"host":"ha.fritz.box","port":1883,"username":"","password":""}
```

It can be sent with the provisioning component's `esp_prov.py --custom_data`
option. To clear Wi-Fi and MQTT settings, hold the ESP's BOOT button for five
seconds while the firmware is running.

## MQTT

- `em3378d/forecast`: retained current weather and five-day forecast from HA
- `em3378d/state`: station sensors, BMP388 readings, and Wi-Fi RSSI
- `em3378d/status`: retained `online`/`offline` availability
- `homeassistant/sensor/em3378d/...`: retained MQTT discovery documents

## Optional BMP388

The sensor uses I2C on GPIO6 (SDA) and GPIO7 (SCL). At startup the firmware
checks addresses `0x76` and `0x77` once. If neither responds with a BMP388 chip
ID, barometer support stays disabled until the next boot.
