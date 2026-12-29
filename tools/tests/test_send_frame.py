"""Direct USB frame upload to the XR872 Bigme frames (F7 and F13).

The F13 shares the F7's XR872 console and `frame` protocol, but its frame is
five times larger (960,000 B, two 600-column halves). These tests drive
``send_frame`` against a scripted device so the protocol handling, the
console catch and the calibration tool's serial path are checked without
hardware.
"""

from __future__ import annotations

import os
import sys
import zlib
from types import SimpleNamespace
from typing import cast

import pytest
from serial import Serial

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "..", "python"))

import color_calibrate
import color_measure_f7
import send_frame as sf
from hokku.screens.bigme_f7 import bootstrap
from hokku.screens.registry import DISPLAY_REGISTRY

STOCK_PACKET_START = b"\xac\x5a"


class FakeXR872:
    """A scripted Hokku XR872 console, as seen through pyserial.

    ``announce`` is the frame size the device puts in its READY line.
    ``ack_stall_reads`` empty reads precede every chunk ACK, the way a slow
    CH340 round trip outlasts the port's 0.3 s read timeout.
    """

    def __init__(self, announce: int, ack_stall_reads: int = 0) -> None:
        self.announce = announce
        self.ack_stall_reads = ack_stall_reads
        self.timeout = 0.3
        self.dtr = False
        self.rts = False
        self.closed = False
        self.writes: list[bytes] = []
        self.received = bytearray()
        self._tx = bytearray()
        self._stall = 0
        self._uploading = False

    def write(self, data: bytes) -> int:
        data = bytes(data)
        self.writes.append(data)
        if self._uploading:
            self.received += data
            self._stall = self.ack_stall_reads
            self._tx += sf.ACK
            if len(self.received) >= self.announce:
                self._uploading = False
                crc = zlib.crc32(bytes(self.received))
                self._tx += f"DONE {crc:08X}\r\n".encode()
                self._tx += b"hokku: frame received - refreshing\r\n"
                self._tx += b"REFRESHED\r\n"
        elif data == b"frame\r\n" and self.announce == 960_000:
            self._tx += b"FRAME CRC32 REQUIRED\r\n"
        elif data.startswith(b"frame ") or data == b"frame\r\n":
            self._uploading = True
            self._tx += f"READY {self.announce} {sf.CHUNK_BYTES}\r\n".encode()
        elif data == b"interactive on\r\n":
            self._tx += b"OK interactive engaged\r\n"
        return len(data)

    def read(self, size: int = 1) -> bytes:
        if self._stall:
            self._stall -= 1
            return b""
        out = bytes(self._tx[:size])
        del self._tx[:size]
        return out

    def flush(self) -> None:
        pass

    def reset_input_buffer(self) -> None:
        self._tx.clear()

    def close(self) -> None:
        self.closed = True


@pytest.fixture(scope="module")
def f13():
    return DISPLAY_REGISTRY["bigme_f13"]


def test_f13_target_uploads_whole_frame_with_slow_acks(f13):
    data = sf.target_frame(f13)
    assert len(data) == f13.total_bytes == 960_000

    dev = FakeXR872(announce=len(data), ack_stall_reads=3)
    assert sf.send_frame(cast(Serial, dev), data, "target", verbose=False)

    assert bytes(dev.received) == data
    assert dev.writes[1] == f"frame {zlib.crc32(data):08X}\n".encode()
    chunks = dev.writes[2:]
    assert len(chunks) == -(-len(data) // sf.CHUNK_BYTES)
    assert all(len(c) <= sf.CHUNK_BYTES for c in chunks)


def test_missing_ack_aborts_within_bound(monkeypatch, f13):
    monkeypatch.setattr(sf, "ACK_TIMEOUT_S", 0.05)
    data = sf.solid_frame(f13, 0)
    dev = FakeXR872(announce=len(data), ack_stall_reads=10**9)
    assert not sf.send_frame(cast(Serial, dev), data, "black", verbose=False)
    assert len(dev.writes) == 3  # frame, CRC, then the first chunk only


def test_wrong_model_frame_is_refused_before_any_chunk(f13):
    # An F7 answering READY for its own 192,000 B frame must not be fed an F13 one.
    f7_total = DISPLAY_REGISTRY["bigme_f7"].total_bytes
    dev = FakeXR872(announce=f7_total)
    assert not sf.send_frame(cast(Serial, dev), sf.solid_frame(f13, 1), "white", verbose=False)
    assert dev.writes == [b"frame\r\n"]


def test_f13_console_is_caught_like_f7_and_never_sent_stock_packets(monkeypatch):
    dev = FakeXR872(announce=960_000)
    caught: list[str] = []

    def fake_catch(port: str, deadline_s: float):
        caught.append(port)
        return dev

    monkeypatch.setattr(color_measure_f7, "catch_console", fake_catch)
    assert sf.open_device("PORT", "bigme_f13", timeout_s=1.0) is dev
    assert caught == ["PORT"]
    assert dev.writes == [b"interactive on\r\n"]


class _ConsolePort:
    """The pyserial ``Serial`` that ``bootstrap._open_console`` opens."""

    def __init__(self, reply: bytes) -> None:
        self.reply = reply
        self.writes: list[bytes] = []
        self.closed = False
        self.lines_asserted_at_open: bool | None = None
        self.dtr = True
        self.rts = True

    def open(self) -> None:
        self.lines_asserted_at_open = self.dtr or self.rts

    def reset_input_buffer(self) -> None:
        pass

    def write(self, data: bytes) -> int:
        self.writes.append(bytes(data))
        return len(data)

    def flush(self) -> None:
        pass

    def read(self, size: int = 1) -> bytes:
        return self.reply[:size]

    def close(self) -> None:
        self.closed = True


@pytest.mark.parametrize(
    ("reply", "answers"),
    [(b"cfg: name='frame'\r\n", True), (b"", False)],
    ids=["hokku-firmware", "stock-or-asleep"],
)
def test_console_catch_writes_only_hokku_console_text(monkeypatch, reply, answers):
    monkeypatch.setattr(bootstrap.time, "sleep", lambda _s: None)
    port = _ConsolePort(reply)
    serial_module = SimpleNamespace(Serial=lambda: port, SerialException=OSError)

    s = bootstrap._open_console("PORT", serial_module)

    assert (s is port) is answers
    assert port.closed is not answers
    assert port.lines_asserted_at_open is False
    assert port.writes == [b"cfg show\r\n"]
    assert not any(STOCK_PACKET_START in w for w in port.writes)


def test_calibrate_serial_path_catches_f13_console(monkeypatch, tmp_path, f13):
    data = sf.target_frame(f13)
    dev = FakeXR872(announce=len(data))
    opened: list[tuple[str, str]] = []

    def fake_open(port: str, model: str, timeout_s: float = 0.0, interactive: bool = True):
        opened.append((port, model))
        return dev

    monkeypatch.setattr(sf, "open_device", fake_open)
    shown = color_calibrate.SerialTargetDisplay("PORT").show("bigme_f13", data, tmp_path / "t.png")

    assert shown
    assert opened == [("PORT", "bigme_f13")]
    assert bytes(dev.received) == data
    assert dev.closed


def test_calibrate_f13_target_is_a_full_frame_with_physical_patch_sizes(tmp_path):
    manifest, panel_bytes, png_path = color_calibrate.build_target("bigme_f13", tmp_path)

    assert len(panel_bytes) == 960_000
    assert (tmp_path / "colorcal_bigme_f13.bin").read_bytes() == panel_bytes
    assert png_path.exists()
    # A ~6 mm meter aperture needs patches far larger than itself on 13.3" glass.
    assert all(p["patch_mm"] and p["patch_mm"] > 20 for p in manifest["patches"])
