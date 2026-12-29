"""Tests for the read-only stock Bigme identity query (hokku.common.xr872.identity).

Hardware-free: a scripted fake port stands in for the CH340, and a fake clock
makes the reply deadline deterministic. Every serial number here is synthetic.
"""

from __future__ import annotations

import dataclasses
import logging

import pytest

from hokku.common.xr872 import identity
from hokku.common.xr872.identity import (
    MODEL_BIGME_F7,
    MODEL_BIGME_F7PRO,
    MODEL_BIGME_F13,
    StockIdentity,
    identify_stock,
)

# The identity request as it appears on the wire: AC 5A, cmd 0x23, big-endian
# length 2, "SN", then the XOR of the preceding bytes.
REQUEST = bytes.fromhex("ac 5a 23 00 02 53 4e ca")
SYNTHETIC_F13_SERIAL = "F13SYNTH0000000000"


class _Clock:
    def __init__(self) -> None:
        self.now = 1000.0

    def monotonic(self) -> float:
        return self.now


class FakePort:
    """Serves scripted reads at line rate; an empty read costs the full read timeout."""

    def __init__(self, clock: _Clock, chunks: list[bytes], timeout: float | None = 2.5) -> None:
        self._clock = clock
        self._chunks = list(chunks)
        self.timeout = timeout
        self.written: list[bytes] = []
        self.resets = 0

    def reset_input_buffer(self) -> None:
        self.resets += 1

    def write(self, data: bytes, /) -> int:
        assert self.resets, "pending input must be discarded before the request"
        self.written.append(bytes(data))
        return len(data)

    def flush(self) -> None:
        pass

    def read(self, size: int = 1, /) -> bytes:
        assert self.timeout is not None and self.timeout <= 0.05
        if self._chunks:
            chunk = self._chunks.pop(0)
            assert len(chunk) <= size
            if chunk:
                self._clock.now += len(chunk) * 10 / 115200
                return chunk
        self._clock.now += self.timeout
        return b""


def _pkt(cmd: int, payload: bytes) -> bytes:
    head = b"\xac\x5a" + bytes([cmd]) + len(payload).to_bytes(2, "big") + payload
    x = 0
    for b in head:
        x ^= b
    return head + bytes([x])


def _reply(body: str) -> bytes:
    return _pkt(0x23, body.encode("ascii"))


@pytest.fixture
def clock(monkeypatch) -> _Clock:
    c = _Clock()
    monkeypatch.setattr(identity.time, "monotonic", c.monotonic)
    return c


def _identify(clock: _Clock, chunks: list[bytes], timeout: float = 1.0):
    port = FakePort(clock, chunks)
    return identify_stock(port, timeout=timeout), port


# ── request ───────────────────────────────────────────────────────────────────


def test_sends_only_the_identity_request(clock):
    _, port = _identify(clock, [_reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;")])
    assert port.written == [REQUEST]
    assert identity.IDENTIFY_REQUEST == REQUEST


def test_restores_the_callers_read_timeout(clock):
    result, port = _identify(clock, [])
    assert result is None
    assert port.timeout == 2.5


def test_restores_timeout_when_the_port_fails(clock):
    class Broken(FakePort):
        def read(self, size: int = 1, /) -> bytes:
            raise OSError("port vanished")

    port = Broken(clock, [])
    with pytest.raises(OSError):
        identify_stock(port)
    assert port.timeout == 2.5


# ── model detection ───────────────────────────────────────────────────────────


@pytest.mark.parametrize(
    ("serial_number", "model"),
    [
        (SYNTHETIC_F13_SERIAL, MODEL_BIGME_F13),
        ("F7PROSYNTH000000", MODEL_BIGME_F7PRO),
        ("F7SYNTH000000000", MODEL_BIGME_F7),
        ("F8SYNTH000000000", None),
        ("X13SYNTH00000000", None),
    ],
)
def test_model_from_serial_prefix(clock, serial_number, model):
    result, _ = _identify(clock, [_reply(f"SN:{serial_number};VR:2.2.8;")])
    assert result == StockIdentity(model_id=model, firmware_version="2.2.8")


def test_identity_holds_no_serial_and_is_immutable(clock):
    result, _ = _identify(clock, [_reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;")])
    assert result is not None
    assert [f.name for f in dataclasses.fields(result)] == ["model_id", "firmware_version"]
    assert "SYNTH" not in repr(result)
    with pytest.raises(dataclasses.FrozenInstanceError):
        result.model_id = MODEL_BIGME_F7  # type: ignore[misc]


def test_extra_fields_after_the_version_are_tolerated(clock):
    result, _ = _identify(clock, [_reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;HW:1;")])
    assert result == StockIdentity(MODEL_BIGME_F13, "2.2.8")


# ── framing ───────────────────────────────────────────────────────────────────


def test_reply_split_into_single_bytes(clock):
    pkt = _reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;")
    result, _ = _identify(clock, [pkt[i : i + 1] for i in range(len(pkt))])
    assert result == StockIdentity(MODEL_BIGME_F13, "2.2.8")


def test_reply_after_noise_and_false_starts(clock):
    good = _reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;")
    bad_xor = bytearray(_reply("SN:F7SYNTH0000;VR:9.9.9;"))
    bad_xor[-1] ^= 0xFF
    noise = (
        b"boot log text\r\n\xac"  # trailing AC split from its 5A across reads
        + b"\x5a\x23\xff\xff"  # implausible length
        + bytes(bad_xor)
        + _pkt(0x25, b"V:4012;")  # valid packet, other command
        + REQUEST  # loopback echo of our own request
        + b"\xac\xac"
    )
    result, _ = _identify(clock, [noise[:16], noise[16:], good[:7], good[7:]])
    assert result == StockIdentity(MODEL_BIGME_F13, "2.2.8")


def test_reply_followed_by_more_data_in_the_same_read(clock):
    pkt = _reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;") + _pkt(0x25, b"V:4012;")
    result, _ = _identify(clock, [pkt])
    assert result == StockIdentity(MODEL_BIGME_F13, "2.2.8")


def test_length_is_big_endian(clock):
    good = _reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;")
    swapped = bytearray(good)
    swapped[3], swapped[4] = swapped[4], swapped[3]
    swapped[-1] = 0
    for b in swapped[:-1]:
        swapped[-1] ^= b
    result, _ = _identify(clock, [bytes(swapped)])
    assert result is None


def test_bad_checksum_is_rejected(clock):
    pkt = bytearray(_reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;"))
    pkt[-1] ^= 0x01
    result, _ = _identify(clock, [bytes(pkt)])
    assert result is None


def test_truncated_reply_times_out(clock):
    pkt = _reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;")
    start = clock.now
    result, _ = _identify(clock, [pkt[:-3]], timeout=0.5)
    assert result is None
    assert clock.now - start == pytest.approx(0.5, abs=0.06)


def test_no_reply_is_bounded_by_the_timeout(clock):
    start = clock.now
    result, port = _identify(clock, [], timeout=0.3)
    assert result is None
    assert clock.now - start == pytest.approx(0.3, abs=0.06)
    assert port.written == [REQUEST]


def test_endless_noise_is_bounded_by_the_timeout(clock):
    start = clock.now
    result, _ = _identify(clock, [b"\xac\x5a\x23\x00"] * 10_000, timeout=0.3)
    assert result is None
    assert clock.now - start <= 0.3 + 0.06


# ── payload validation ───────────────────────────────────────────────────────


@pytest.mark.parametrize(
    "body",
    [
        b"",
        f"VR:2.2.8;SN:{SYNTHETIC_F13_SERIAL};".encode(),  # serial must come first
        f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8".encode(),  # unterminated version
        f"SN:{SYNTHETIC_F13_SERIAL};".encode(),  # no version
        f"SN:{SYNTHETIC_F13_SERIAL};VR:;".encode(),  # empty version
        f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8<b>;".encode(),  # unsafe version text
        f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;VR:2.2.9;".encode(),  # duplicate field
        f"SN:{SYNTHETIC_F13_SERIAL};garbage;VR:2.2.8;".encode(),  # field without key
        b"SN:;VR:2.2.8;",  # empty serial
        f"SN:{SYNTHETIC_F13_SERIAL}\n;VR:2.2.8;".encode(),  # control character
        b"SN:F13\xff\xfe;VR:2.2.8;",  # not ASCII
    ],
)
def test_malformed_identity_payload_is_rejected(clock, body):
    pkt = _pkt(0x23, body)
    # A well-formed reply queued behind it is not consulted: the frame already answered.
    result, _ = _identify(clock, [pkt, _reply(f"SN:{SYNTHETIC_F13_SERIAL};VR:2.2.8;")])
    assert result is None


def test_device_text_never_reaches_the_logs(clock, caplog):
    caplog.set_level(logging.DEBUG, logger=identity.__name__)
    unit_serial = "F13SYNTHPRIVATE001"
    bad_xor = bytearray(_reply(f"SN:{unit_serial};VR:1.0.0;"))
    bad_xor[-1] ^= 0xFF
    _identify(clock, [bytes(bad_xor), _pkt(0x23, f"SN:{unit_serial};VR:<x>;".encode())])
    _identify(clock, [_reply(f"SN:{unit_serial};VR:2.2.8;")])
    assert caplog.records, "the rejection paths are expected to log something"
    assert "SYNTHPRIVATE" not in caplog.text
    assert "<x>" not in caplog.text
