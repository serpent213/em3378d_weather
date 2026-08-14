#!/usr/bin/env python3
"""Relay EM3378D frames between the USB MITM firmware and Emax UDP."""

from __future__ import annotations

import argparse
import datetime as dt
import errno
import json
import os
from pathlib import Path
import select
import socket
import sys
import termios
import time
import tty
from typing import Any


DEFAULT_SERVER = "CONNECT.EMAXLIFE.NET"
DEFAULT_PORT = 10000


def parse_firmware_line(line: str) -> dict[str, Any]:
    """Parse one line from the MITM firmware without interpreting Emax data."""
    if not line.startswith("@"):
        return {"event": "serial_noise", "text": line}

    parts = line[1:].split(" ", 2)
    event = parts[0].lower()
    result: dict[str, Any] = {"event": event}
    if len(parts) >= 2:
        try:
            result["device_us"] = int(parts[1])
        except ValueError:
            result["text"] = " ".join(parts[1:])
            return result
    if len(parts) == 3:
        value = parts[2]
        if event in {"uart_rx", "uart_tx", "cloud_tx"}:
            try:
                result["data"] = bytes.fromhex(value)
            except ValueError:
                result["event"] = "malformed_firmware_line"
                result["text"] = line
        else:
            result["text"] = value
    return result


def cloud_rx_command(data: bytes) -> bytes:
    return b"@CLOUD_RX " + data.hex().encode("ascii") + b"\n"


def packet_summary(data: bytes) -> str:
    if len(data) >= 12 and data[:3] == b"\xaa<W":
        return f"{data[10]:02x}/{data[11]:02x} {len(data)}B"
    return f"unframed {len(data)}B"


class PosixSerial:
    def __init__(self, path: str, baud: int = 115200) -> None:
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self._old_attrs = termios.tcgetattr(self.fd)
        tty.setraw(self.fd, termios.TCSANOW)
        attrs = termios.tcgetattr(self.fd)
        speed = getattr(termios, f"B{baud}")
        attrs[4] = speed
        attrs[5] = speed
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)

    def read(self, size: int = 4096) -> bytes:
        try:
            return os.read(self.fd, size)
        except BlockingIOError:
            return b""

    def write(self, data: bytes) -> None:
        view = memoryview(data)
        while view:
            try:
                written = os.write(self.fd, view)
                view = view[written:]
            except BlockingIOError:
                select.select([], [self.fd], [], 1.0)

    def close(self) -> None:
        try:
            termios.tcsetattr(self.fd, termios.TCSANOW, self._old_attrs)
        except termios.error:
            pass
        os.close(self.fd)


class Capture:
    def __init__(self, path: Path) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        self.path = path
        self.file = path.open("a", encoding="utf-8", buffering=1)

    def add(self, event: str, **fields: Any) -> None:
        record: dict[str, Any] = {
            "time": dt.datetime.now(dt.timezone.utc).isoformat(timespec="milliseconds"),
            "monotonic_ns": time.monotonic_ns(),
            "event": event,
        }
        for key, value in fields.items():
            record[key] = value.hex() if isinstance(value, bytes) else value
        self.file.write(json.dumps(record, separators=(",", ":")) + "\n")

    def close(self) -> None:
        self.file.close()


def default_capture_path() -> Path:
    stamp = dt.datetime.now().astimezone().strftime("%Y%m%d-%H%M%S")
    return Path("captures") / f"emax-{stamp}.jsonl"


def run_proxy(args: argparse.Namespace) -> int:
    capture = Capture(args.output)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.connect((args.server, args.port))
    peer = udp.getpeername()
    serial: PosixSerial | None = None
    line_buffer = bytearray()
    saw_pong = False
    next_handshake = 0.0
    next_serial_attempt = 0.0
    end_time = time.monotonic() + args.duration if args.duration else None

    capture.add("proxy_start", serial=args.serial, server=peer[0], port=peer[1])
    print(f"capture: {capture.path}")
    print(f"relay: {args.serial} <-> {peer[0]}:{peer[1]}", flush=True)

    def serial_disconnected(error: BaseException) -> None:
        nonlocal serial, saw_pong, next_serial_attempt
        capture.add("serial_disconnected", error=str(error))
        print(f"serial disconnected: {error}; waiting for {args.serial}", flush=True)
        if serial is not None:
            try:
                serial.close()
            except OSError:
                pass
        serial = None
        saw_pong = False
        next_serial_attempt = time.monotonic() + 1.0

    try:
        while end_time is None or time.monotonic() < end_time:
            now = time.monotonic()
            if serial is None and now >= next_serial_attempt:
                try:
                    serial = PosixSerial(args.serial, args.baud)
                    capture.add("serial_connected", serial=args.serial)
                    print(f"serial connected: {args.serial}", flush=True)
                    line_buffer.clear()
                    next_handshake = 0.0
                except OSError as error:
                    next_serial_attempt = now + 1.0
                    capture.add("serial_open_failed", error=str(error))

            if serial is not None and now >= next_handshake:
                # This is both the startup handshake and a firmware heartbeat.
                try:
                    serial.write(b"@PING\n@ONLINE 1\n")
                    next_handshake = now + (2.0 if saw_pong else 1.0)
                except OSError as error:
                    serial_disconnected(error)

            inputs: list[Any] = [udp]
            if serial is not None:
                inputs.append(serial.fd)
            try:
                readable, _, _ = select.select(inputs, [], [], 0.5)
            except OSError as error:
                if serial is not None:
                    serial_disconnected(error)
                    continue
                raise

            if serial is not None and serial.fd in readable:
                try:
                    chunk = serial.read()
                    if not chunk:
                        raise OSError(errno.ENXIO, "serial device closed")
                    line_buffer.extend(chunk)
                    while b"\n" in line_buffer:
                        raw_line, _, remainder = line_buffer.partition(b"\n")
                        line_buffer = bytearray(remainder)
                        line = raw_line.rstrip(b"\r").decode("ascii", errors="replace")
                        parsed = parse_firmware_line(line)
                        event = parsed.pop("event")
                        capture.add(event, **parsed)
                        if event == "pong":
                            saw_pong = True
                        if event == "cloud_tx" and "data" in parsed:
                            data = parsed["data"]
                            udp.send(data)
                            print(f"station -> Emax  {packet_summary(data)}", flush=True)
                except OSError as error:
                    serial_disconnected(error)

            if udp in readable:
                data = udp.recv(4096)
                capture.add("cloud_rx", data=data, server=peer[0], port=peer[1])
                if serial is None:
                    capture.add("cloud_rx_dropped", data=data, reason="serial_disconnected")
                else:
                    try:
                        serial.write(cloud_rx_command(data))
                        print(f"Emax -> station  {packet_summary(data)}", flush=True)
                    except OSError as error:
                        capture.add("cloud_rx_dropped", data=data, reason=str(error))
                        serial_disconnected(error)
    except KeyboardInterrupt:
        print("stopped")
    finally:
        try:
            if serial is not None:
                serial.write(b"@ONLINE 0\n")
        except OSError:
            pass
        capture.add("proxy_stop")
        udp.close()
        capture.close()
        if serial is not None:
            serial.close()
    return 0


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True, help="USB serial device path")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--server", default=DEFAULT_SERVER)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument(
        "--duration",
        type=float,
        default=0,
        help="stop after this many seconds; zero means until interrupted",
    )
    parser.add_argument("--output", type=Path, default=default_capture_path())
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        return run_proxy(args)
    except (OSError, RuntimeError, socket.gaierror) as error:
        if isinstance(error, OSError) and error.errno == errno.ENOENT:
            message = f"serial device not found: {args.serial}"
        else:
            message = str(error)
        print(f"error: {message}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
