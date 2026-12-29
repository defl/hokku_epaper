#!/usr/bin/env python3
"""Private, non-echoing F13 Wi-Fi setup. No credential arguments or raw serial logging."""

from __future__ import annotations

import argparse
import getpass
import ipaddress
import re
import struct
import sys
import time
import warnings
import zlib

import serial
from serial.tools import list_ports


def packet(ssid: bytes, key: bytes) -> bytes:
    if not (1 <= len(ssid) <= 32 and 8 <= len(key) <= 63) or b"\x00" in ssid + key:
        raise ValueError("Expected a 1-32 byte SSID and 8-63 byte passphrase without NULs")
    body = struct.pack("<BB32s64s", len(ssid), len(key), ssid, key)
    return body + struct.pack("<I", zlib.crc32(body))


def save_command(url: str) -> bytes:
    match = re.fullmatch(r"http://([0-9.]+)(?::([1-9][0-9]{0,4}))?/hokku/screen/", url)
    if not match or int(match[2] or 80) > 65535:
        raise ValueError("Expected http://<private IPv4>[:port]/hokku/screen/")
    host = ipaddress.IPv4Address(match[1])
    if not any(
        host in ipaddress.IPv4Network(n) for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")
    ):
        raise ValueError("Not a private LAN address")
    return b"guard save " + url.encode("ascii")


def provision(port: str, data: bytes, save_url: str | None) -> None:
    command = save_command(save_url) if save_url is not None else b"join"
    if len(data) != 102 or packet(data[2 : 2 + data[0]], data[34 : 34 + data[1]]) != data:
        raise ValueError("Invalid credential packet")
    devices = [p for p in list_ports.comports() if p.device == port]
    if len(devices) != 1 or (devices[0].vid, devices[0].pid) != (0x1A86, 0x7523):
        raise ValueError("Choose the attached F13's CH340 explicitly")
    link = serial.Serial(baudrate=115200, timeout=0.04, write_timeout=2, exclusive=True)
    link.port = port
    link.dtr = link.rts = False

    def send(line: bytes) -> None:
        link.reset_input_buffer()
        link.write(line + b"\n")
        link.flush()

    def received(marker: bytes, seconds: float) -> bool:
        end = time.monotonic() + seconds
        buf = b""
        while time.monotonic() < end:
            buf = (buf + link.read(max(1, link.in_waiting)))[-1024:]
            if marker in buf:
                return True
        return False

    with link:
        send(b"\nstatus")
        link.timeout = 1
        status = link.read(2048)
        link.timeout = 0.04
        guarded = b"slot=1 HOKKU_GUARDED:1; idle=1 ota=off" in status
        if not (
            b"model=bigme_f13 image=HOKKU_TARGET:bigme_f13; HOKKU_TRIAL:1;" in status
            and b"boot_cfg=seq 0 VERIFIED" in status
            and (guarded or (save_url is None and b"slot=1 trial: RAM network" in status))
        ):
            raise ValueError("No matching idle F13 and verified stock fallback; nothing sent")
        send(command)
        if not received(b"JOIN READY\n", 2):
            raise ValueError("No binary handshake; credentials not sent")
        if link.write(data) != 102 or not received(b"JOIN ACCEPTED\n", 10):
            raise ValueError("Provisioning unconfirmed. Check the device before any retry")
        for _ in range(20):
            send(b"link")
            if received(b"LINK UP", 1.5):
                return
        raise ValueError("Settings accepted but DHCP not confirmed")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--save-url", help="guarded build only: persist credentials and this URL")
    args = parser.parse_args()
    if not sys.stdin.isatty():
        parser.error("Use a private terminal")
    if args.save_url is not None:
        print("Replaces the unencrypted Wi-Fi record in the F13 private sector at 0x500000.")
        if input("Type save-wifi to continue: ") != "save-wifi":
            return 1
    warnings.simplefilter("error", getpass.GetPassWarning)
    try:
        data = packet(getpass.getpass("SSID: ").encode(), getpass.getpass("Passphrase: ").encode())
        provision(args.port, data, args.save_url)
    except (getpass.GetPassWarning, EOFError, OSError, ValueError) as error:
        print(f"Stopped: {error}", file=sys.stderr)
        return 1
    print("Associated; DHCP lease confirmed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
