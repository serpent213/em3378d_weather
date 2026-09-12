#!/usr/bin/env python3
"""Emit an em3378d/forecast payload that puts raw LCD condition codes on the panel.

This is the tool that mapped the console's condition-code table (protocol.md,
"52/31 condition codes"). Waiting for weather would have decoded a handful of
the twenty conditions the W4 manual names; since the firmware is the server,
the codes can be asked for directly instead: `condition_code` overrides the
mapped value, so a run puts four chosen codes on the four future panels. Kept
because the same trick answers any future question about the panel.

The Today panel is excluded deliberately. It animates and renders the same code
differently from the smaller future panels, so it is pinned to 0x00 across every
run and acts as a control -- if Today ever stops showing Sunny, something other
than the swept code changed.

Each future day's high temperature is set to its own code, so a photograph
carries its own labels and needs no notes. That doubles as an acceptance check:
the console silently ignores a forecast it dislikes, and a stale panel shows the
previous run's temperatures rather than the ones just sent.

Eight runs of four cover 0x00-0x1f -- enough for a 5-bit field and for a 20-entry
index, with the 12 values past the manual's list being exactly where a bitfield
would reveal itself by rendering combinations nobody named.

Publish RETAINED. The bridge board draws its power from the console's module
socket, so power-cycling the console reboots the ESP32 too, and the forecast is
held in RAM -- NVS stores only the MQTT settings. A plain publish is therefore
lost at exactly the moment it is needed: the firmware comes back with
s_weather_valid false, serves the console nothing, and the console keeps showing
the forecast it already had, which looks entirely normal and is not yours.
Retained, the broker re-delivers on resubscribe, well before the console
finishes its cold start and asks.

Usage:
    python3 tools/icon_sweep.py <run 0-7> \
        | mosquitto_pub -h ha -t em3378d/forecast -r -s
    python3 tools/icon_sweep.py --base 0x1c | ...

Then power-cycle the console and photograph the strip. The battery compartment
is unpopulated, so the barrel jack is the only supply -- but bulk capacitance
alone carried it through the USB-C supply's output resets on 2026-09-11 without
dropping its cached sensor readings, so pull the jack and wait for the panel to
go fully dark before reconnecting.

Afterwards, clear the retained value or it outlives the sweep and quietly
overrides every real forecast Home Assistant publishes:

    mosquitto_pub -h ha -t em3378d/forecast -r -n
"""

import argparse
import json
import sys

CONTROL_CODE = 0x00  # Sunny, pinned on the Today panel every run
DAYS = 5


def payload(base: int) -> dict:
    # Fixed synthetic current conditions: nothing here is under test, and holding
    # them constant keeps the only variable the four condition codes.
    doc = {
        "condition": "sunny",
        "temperature_c": 20.0,
        "humidity_pct": 50.0,
        "dew_point_c": 10.0,
        "feels_like_c": 20.0,
        "pressure_hpa": 1013.0,
        "wind_speed_kmh": 0.0,
        "wind_direction_deg": 0.0,
        "forecast": [],
    }
    for slot in range(DAYS):
        code = CONTROL_CODE if slot == 0 else base + slot - 1
        doc["forecast"].append({
            # Required by the parser and then overridden; the sweep never relies
            # on this string meaning anything.
            "condition": "sunny",
            "condition_code": code,
            # Held at zero so precipitation probability cannot influence what the
            # panel draws. One variable at a time.
            "precipitation_probability": 0,
            "temperature_c": float(code),
            "low_temperature_c": 0.0,
        })
    return doc


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument("run", nargs="?", type=int, help="run index 0-7")
    group.add_argument("--base", type=lambda v: int(v, 0), help="first code of the run")
    group.add_argument("--codes", help="comma-separated codes for the four future "
                                       "panels, e.g. 0x20,0x40,0x80,0xff -- for "
                                       "probing a spread rather than a block")
    args = ap.parse_args()

    if args.codes is not None:
        codes = [int(v, 0) for v in args.codes.split(",")]
        if len(codes) != DAYS - 1:
            ap.error(f"--codes needs exactly {DAYS - 1} values")
        if any(not 0 <= c <= 0xff for c in codes):
            ap.error("codes must stay within 0x00-0xff")
        # Labelled by panel position, not by code: a spread reaches values whose
        # degree reading would be unusable (0xff would show as 255 C, if the
        # panel renders it at all), and an unreadable label cannot be
        # distinguished from a rejected frame. The legend goes to stderr so the
        # payload on stdout stays pipeable.
        doc = payload(0)
        for slot, code in enumerate(codes, start=1):
            doc["forecast"][slot]["condition_code"] = code
            doc["forecast"][slot]["temperature_c"] = float(slot)
        for slot, code in enumerate(codes, start=1):
            print(f"label {slot} = 0x{code:02x}", file=sys.stderr)
        print(json.dumps(doc))
        return

    if args.base is not None:
        base = args.base
    else:
        if not 0 <= args.run <= 7:
            ap.error("run must be 0-7")
        base = args.run * 4

    codes = [base + i for i in range(DAYS - 1)]
    if any(c > 0xff for c in codes):
        ap.error("codes must stay within 0x00-0xff")
    print(json.dumps(payload(base)))


if __name__ == "__main__":
    main()
