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


class SetupError(ValueError):
    """Only fixed, credential-free messages may be shown to the operator."""


def packet(ssid: bytes, key: bytes) -> bytes:
    if not (1 <= len(ssid) <= 32 and 8 <= len(key) <= 63) or b"\x00" in ssid or b"\x00" in key:
        raise SetupError("Expected a 1-32 byte SSID and 8-63 byte passphrase without NULs")
    body = struct.pack("<BB32s64s", len(ssid), len(key), ssid, key)
    return body + struct.pack("<I", zlib.crc32(body))


def _url(url: str, *, production: bool) -> bytes:
    match = re.fullmatch(r"http://([a-zA-Z0-9.-]+)(?::([1-9][0-9]{0,4}))?/hokku/screen/", url)
    if not match or len(url) >= 128 or int(match[2] or 80) > 65535:
        raise SetupError("Expected http://<LAN host>[:port]/hokku/screen/")
    host = match[1]
    try:
        ip = ipaddress.IPv4Address(host)
    except ipaddress.AddressValueError:
        # Match the firmware grammar; never resolve the target on the host.
        if not production or not re.fullmatch(
            r"(?:[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?\.)+[a-zA-Z]{2,63}", host
        ):
            raise SetupError("Invalid LAN address for this firmware") from None
    else:
        if str(ip) != host or not any(
            ip in ipaddress.IPv4Network(n)
            for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")
        ):
            raise SetupError("Not a private LAN address")
    return url.encode("ascii")


def save_command(url: str) -> bytes:
    return b"guard save " + _url(url, production=False)


def _command(save_url: str | None, provision_url: str | None) -> bytes:
    if provision_url is not None:
        if save_url is not None:
            raise SetupError("Choose only one storage mode")
        return b"provision " + _url(provision_url, production=True)
    return save_command(save_url) if save_url is not None else b"join"


def _check_target(status: bytes, *, production: bool, save: bool) -> None:
    # Ignore unrelated messages but never combine duplicate or conflicting status replies.
    lines = [line.rstrip(b"\r") for line in status.split(b"\n")[:-1]]

    def unique(prefix: bytes) -> bytes:
        found = [line for line in lines if line.startswith(b"status: " + prefix)]
        return found[0] if len(found) == 1 else b""

    ident = unique(b"fw=")
    slot = unique(b"slot=")
    if not re.fullmatch(
        rb"status: fw=\S+ model=bigme_f13 image=HOKKU_TARGET:bigme_f13; HOKKU_TRIAL:"
        + (b"0;" if production else b"1;"),
        ident,
    ):
        raise SetupError("Wrong or ambiguous F13 firmware; credentials not sent")
    if production:
        if not re.fullmatch(rb"status: slot=[01] rollback_armed=[01](?: confirm=.+)?", slot) or (
            unique(b"provision=") != b"status: provision=ready"
        ):
            raise SetupError("No ready production F13; credentials not sent")
    elif not (
        re.fullmatch(rb"status: boot_cfg=seq 0 VERIFIED(?: \(.+\))?", unique(b"boot_cfg="))
        and (
            slot == b"status: slot=1 HOKKU_GUARDED:1; idle=1 ota=off"
            or (not save and slot == b"status: slot=1 trial: RAM network, never confirmed")
        )
    ):
        raise SetupError("No matching idle F13 with verified stock fallback; credentials not sent")


def provision(
    port: str, data: bytes, save_url: str | None = None, *, provision_url: str | None = None
) -> None:
    command = _command(save_url, provision_url)
    production = provision_url is not None
    if len(data) != 102 or packet(data[2 : 2 + data[0]], data[34 : 34 + data[1]]) != data:
        raise SetupError("Invalid credential packet")
    devices = [p for p in list_ports.comports() if p.device == port]
    if len(devices) != 1 or (devices[0].vid, devices[0].pid) != (0x1A86, 0x7523):
        raise SetupError("Choose the attached F13's CH340 explicitly")
    link = serial.Serial(baudrate=115200, timeout=0.04, write_timeout=2, exclusive=True)
    link.port = port
    link.dtr = link.rts = False

    def send(line: bytes) -> None:
        link.reset_input_buffer()
        if link.write(line + b"\n") != len(line) + 1:
            raise SetupError("Incomplete console command; check the device before retrying")
        link.flush()

    def received(marker: bytes, seconds: float) -> bool:
        end = time.monotonic() + seconds
        buf = b""
        while time.monotonic() < end:
            buf += link.read(min(1024, max(1, link.in_waiting)))
            if time.monotonic() >= end or len(buf) > 2048:
                return False
            *lines, buf = buf.split(b"\n")
            for line in lines:
                line = line.rstrip(b"\r")
                if line == marker or line.startswith((b"JOIN ", b"PROVISION ")):
                    return line == marker
        return False

    with link:
        send(b"\nstatus")
        link.timeout = 1
        status = link.read(2048)
        link.timeout = 0.04
        _check_target(status, production=production, save=save_url is not None)
        send(command)
        prefix = b"PROVISION" if production else b"JOIN"
        if not received(prefix + b" READY", 2):
            raise SetupError("No binary handshake; credentials not sent")
        if link.write(data) != 102 or not received(prefix + b" ACCEPTED", 10):
            raise SetupError("Provisioning unconfirmed. Check the device before any retry")
        if production:
            return  # The production ACK confirms both readbacks, not association.
        for _ in range(20):
            send(b"link")
            if received(b"LINK UP", 1.5):
                return
        raise SetupError("Settings accepted but DHCP not confirmed")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--save-url", help="guarded build only: persist credentials and this URL")
    mode.add_argument("--provision-url", help="production only: persist credentials and this URL")
    args, extra = parser.parse_known_args()
    if extra:
        parser.error("Unexpected arguments. Enter credentials only at the private prompts.")
    if not sys.stdin.isatty():
        parser.error("Use a private terminal")
    try:
        _command(args.save_url, args.provision_url)
        if args.provision_url is not None:
            print("Replaces production Wi-Fi and URL and clears migrated guarded credentials.")
            print(
                "Flash is unencrypted and can retain earlier settings. This is not a secure erase."
            )
        elif args.save_url is not None:
            print("Replaces the unencrypted Wi-Fi record in the F13 private sector at 0x500000.")
        if args.save_url is not None or args.provision_url is not None:
            if input("Type save-wifi to continue: ") != "save-wifi":
                return 1
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            data = packet(
                getpass.getpass("SSID: ").encode(), getpass.getpass("Passphrase: ").encode()
            )
        provision(args.port, data, args.save_url, provision_url=args.provision_url)
    except SetupError as error:
        print(f"Stopped: {error}", file=sys.stderr)
        return 1
    except (getpass.GetPassWarning, EOFError, KeyboardInterrupt, OSError, ValueError):
        # A terminal, codec or serial exception may include the offending data.
        print(
            "Stopped: private input or serial I/O interrupted. Check the device before retrying.",
            file=sys.stderr,
        )
        return 1
    if args.provision_url is not None:
        print("Production settings saved and verified. Association not confirmed.")
    else:
        print("Associated; DHCP lease confirmed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
