"""F13 Wi-Fi setup against a scripted CH340, never a serial port."""

from __future__ import annotations

import os
import struct
import sys
import zlib
from types import SimpleNamespace

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import f13_join as join

PORT = "/dev/f13-test"
URL = "http://screen.home.arpa:8080/hokku/screen/"
PRIVATE = "http://172.31.1.2/hokku/screen/"
IDENT = b"status: fw=1.2.6 model=bigme_f13 image=HOKKU_TARGET:bigme_f13; HOKKU_TRIAL:0;\r\n"
SLOT = b"status: slot=1 rollback_armed=1 confirm=pending (confirms when a fetch reaches the server)\r\n"
READY = b"status: provision=ready\r\n"
PRODUCTION = IDENT + SLOT + READY
TRIAL = IDENT.replace(b"TRIAL:0", b"TRIAL:1")
GUARDED = TRIAL + b"status: slot=1 HOKKU_GUARDED:1; idle=1 ota=off\r\n"
RAM = TRIAL + b"status: slot=1 trial: RAM network, never confirmed\r\n"
FALLBACK = b"status: boot_cfg=seq 0 VERIFIED (selects slot 0, the other slot)\r\n"
SSID, KEY = b"Example network", b"fake phrase for testing"
BODY = struct.pack("<BB32s64s", len(SSID), len(KEY), SSID, KEY)
DATA = BODY + struct.pack("<I", zlib.crc32(BODY))


class Device:
    status = PRODUCTION
    handshake = b"PROVISION READY\n"
    result = b"PROVISION ACCEPTED\n"
    written = 102

    def __init__(self):
        self.port = None
        self.dtr = self.rts = True
        self.out = b""
        self.writes = []

    def __enter__(self):
        assert self.port == PORT and not self.dtr and not self.rts
        return self

    def __exit__(self, *_):
        pass

    def write(self, data):
        self.writes.append(data)
        if data == b"\nstatus\n":
            self.out = b"status\r\n<ACK> OK\r\n" + self.status
        elif data == DATA:
            self.out = self.result
            return self.written
        elif data == b"link\n":
            self.out = b"LINK UP\r\n"
        else:
            self.out = data + self.handshake
        return len(data)

    def flush(self):
        pass

    def reset_input_buffer(self):
        self.out = b""

    @property
    def in_waiting(self):
        return min(6, len(self.out))  # fragment READY and ACCEPTED across reads

    def read(self, n):
        data, self.out = self.out[:n], self.out[n:]
        return data


@pytest.fixture
def device(monkeypatch):
    dev = Device()
    bridge = SimpleNamespace(device=PORT, vid=0x1A86, pid=0x7523)
    monkeypatch.setattr(join.list_ports, "comports", lambda: [bridge])

    def serial(**kwargs):
        assert kwargs["baudrate"] == 115200 and kwargs["exclusive"]
        return dev

    monkeypatch.setattr(join.serial, "Serial", serial)
    ticks = iter(range(10000))
    monkeypatch.setattr(join, "time", SimpleNamespace(monotonic=lambda: next(ticks) / 100))
    return dev


@pytest.mark.parametrize(
    "url", [URL, PRIVATE, "http://a.local/hokku/screen/", "http://e-2.XYZ:65535/hokku/screen/"]
)
def test_production_one_packet_only_after_ready(device, url):
    join.provision(PORT, join.packet(SSID, KEY), provision_url=url)
    assert device.writes == [b"\nstatus\n", b"provision " + url.encode() + b"\n", DATA]


def test_confirmed_slot_zero(device):
    device.status = IDENT + b"status: slot=0 rollback_armed=0 confirm=confirmed\n" + READY
    join.provision(PORT, DATA, provision_url=URL)
    assert device.writes[-1] == DATA


@pytest.mark.parametrize(
    "status",
    [
        PRODUCTION.replace(b"model=bigme_f13", b"model=bigme_f7"),
        PRODUCTION.replace(b"TARGET:bigme_f13", b"TARGET:bigme_f7"),
        PRODUCTION.replace(b"slot=1", b"slot=2"),
        PRODUCTION.replace(b"armed=1", b"armed=2"),
        PRODUCTION.replace(b"ready", b"busy"),
        IDENT + READY,
        IDENT + SLOT,
        PRODUCTION + b"status: provision=busy\n",
        PRODUCTION + TRIAL,
        PRODUCTION + SLOT,
        PRODUCTION[:-2],
        GUARDED + FALLBACK,
        RAM + FALLBACK,
    ],
)
def test_refuses_ambiguous_or_unready_console(device, status):
    device.status = status
    with pytest.raises(ValueError):
        join.provision(PORT, DATA, provision_url=URL)
    assert device.writes == [b"\nstatus\n"]


@pytest.mark.parametrize(
    "reply",
    [
        b"",
        b"JOIN READY\n",
        b"junk PROVISION READY\n",
        b"PROVISION READY later\n",
        b"PROVISION READY",
        b"PROVISION FAILED\nPROVISION READY\n",
    ],
)
def test_requires_exact_non_echo_handshake(device, reply):
    device.handshake = reply
    with pytest.raises(ValueError, match="handshake"):
        join.provision(PORT, DATA, provision_url=URL)
    assert DATA not in device.writes


@pytest.mark.parametrize(
    ("written", "result"),
    [
        (101, b"PROVISION ACCEPTED\n"),
        (102, b""),
        (102, b"PROVISION FAILED\n"),
        (102, b"JOIN ACCEPTED\n"),
    ],
)
def test_no_retries_after_uncertain_outcome(device, written, result):
    device.written, device.result = written, result
    with pytest.raises(ValueError, match="unconfirmed"):
        join.provision(PORT, DATA, provision_url=URL)
    assert device.writes.count(DATA) == 1 and device.writes[-1] == DATA


@pytest.mark.parametrize(
    "host",
    [
        "8.8.8.8",
        "172.32.1.2",
        "192.168.00.1",
        "10.1",
        "010.1.2.3",
        "0x7f.0.0.1",
        "10.0.0.1:0",
        "a.local:65536",
        "a.local:01",
        "single",
        "bad-.local",
        "user:pass@a.local",
        "a..local",
        ".local",
        "a.local\nstatus",
        "a.local/?token=test",
        "a" * 64 + ".arpa",
        "a." * 60 + "local",
    ],
)
def test_rejects_bad_url_before_open(device, host):
    with pytest.raises(ValueError):
        join.provision(PORT, DATA, provision_url=f"http://{host}/hokku/screen/")
    assert not device.writes


def test_bad_device_and_packet_do_not_write(device, monkeypatch):
    with pytest.raises(ValueError):
        join.provision(PORT, DATA[:-1] + bytes([DATA[-1] ^ 1]), provision_url=URL)
    monkeypatch.setattr(
        join.list_ports, "comports", lambda: [SimpleNamespace(device=PORT, vid=0, pid=0)]
    )
    with pytest.raises(ValueError):
        join.provision(PORT, DATA, provision_url=URL)
    assert not device.writes


@pytest.mark.parametrize(("status", "url"), [(GUARDED, PRIVATE), (GUARDED, None), (RAM, None)])
def test_trial_keeps_binary_join_and_dhcp_check(device, status, url):
    device.status = status + FALLBACK
    device.handshake, device.result = b"JOIN READY\n", b"JOIN ACCEPTED\n"
    join.provision(PORT, DATA, url)
    command = b"guard save " + url.encode() if url else b"join"
    assert device.writes == [b"\nstatus\n", command + b"\n", DATA, b"link\n"]


@pytest.mark.parametrize(
    ("status", "url"),
    [
        (PRODUCTION, None),
        (GUARDED, PRIVATE),
        (GUARDED + FALLBACK, URL),
        (RAM + FALLBACK, PRIVATE),
        (GUARDED.replace(b"idle=1", b"idle=0") + FALLBACK, PRIVATE),
    ],
)
def test_cannot_switch_storage_mode_or_skip_fallback(device, status, url):
    device.status = status
    with pytest.raises(ValueError):
        join.provision(PORT, DATA, url)
    assert not device.writes or device.writes == [b"\nstatus\n"]


def test_cli_never_prints_device_or_exception_data(device, monkeypatch, capsys):
    monkeypatch.setattr(sys, "argv", ["f13_join.py", "--port", PORT, "--provision-url", URL])
    monkeypatch.setattr(sys.stdin, "isatty", lambda: True)
    monkeypatch.setattr("builtins.input", lambda _: "save-wifi")
    prompts = iter([SSID.decode(), KEY.decode()])
    monkeypatch.setattr(join.getpass, "getpass", lambda _: next(prompts))
    write = device.write

    def interrupted(data):
        if data == DATA:
            raise OSError(SSID.decode() + KEY.decode())
        return write(data)

    device.status = SSID + KEY + b"\n" + PRODUCTION
    device.write = interrupted
    assert join.main() == 1
    out, err = capsys.readouterr()
    assert "interrupted" in err
    assert SSID.decode() not in out + err and KEY.decode() not in out + err
