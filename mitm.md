# USB MITM capture

The diagnostic firmware in [`firmware/mitm`](firmware/mitm) has no Wi-Fi
dependency. It preserves the station-facing Lierda AT handshake and control-pin
behavior, while [`tools/emax_proxy.py`](tools/emax_proxy.py) supplies the real
UDP connection from a host.

```text
EM3378D UART <-> ESP32-C6 MITM <-> USB <-> host proxy <-> Emax UDP server
```

The standalone target is in [`firmware/standalone`](firmware/standalone); see
[firmware.md](firmware.md).

## Build and flash

With ESP-IDF exported in the shell:

```sh
cd firmware/mitm
idf.py build
idf.py -p /dev/cu.usbmodem2101 flash
```

Start the proxy before cold-starting the weather-station console:

```sh
python3 tools/emax_proxy.py \
  --serial /dev/cu.usbmodem2101 \
  --duration 86400
```

The default destination is `CONNECT.EMAXLIFE.NET:10000`. Captures are written
as line-buffered JSONL under `captures/`. Each record has a UTC host timestamp,
a host monotonic timestamp, an event type, and raw packet data where applicable.
Both raw station UART chunks and complete UDP frames are recorded.

The USB transport uses newline-delimited ASCII records. The important records
are:

```text
firmware -> host  @CLOUD_TX <device-microseconds> <hex packet>
host -> firmware  @CLOUD_RX <hex packet>
firmware -> host  @UART_RX <device-microseconds> <hex bytes>
firmware -> host  @UART_TX <device-microseconds> <hex bytes>
```

The host sends `@ONLINE 1` after opening its UDP socket. This drives `nLink`
low, matching the original module's linked state on this console. A clean proxy
shutdown sends `@ONLINE 0`.

No Python packages are required. On `vnix86`, only the USB serial device must
be passed into the container; ESP-IDF is not needed because the board is
flashed before it is moved.
