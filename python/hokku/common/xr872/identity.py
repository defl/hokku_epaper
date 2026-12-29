"""Read-only identification of a Bigme frame running its stock (OEM) firmware.

The stock application answers a small packet protocol on the frame's CH340 USB
serial link (115200 8N1). Every packet, in both directions, is::

    AC 5A  <cmd>  <len_hi> <len_lo>  <payload: len bytes>  <xor>

``len`` is the payload length, big-endian, and ``xor`` is the XOR of every
preceding byte of the packet, starting at ``AC``. Command ``0x23`` with payload
``SN`` asks the frame who it is; it replies with command ``0x23`` and an ASCII
payload ``SN:<serial>;VR:<firmware>;``. The model is the serial's prefix.

:func:`identify_stock` sends exactly that one request and nothing else: no mode
change, no DTR/RTS toggling, no write of any kind. It is safe to run against a
frame whose firmware must not be disturbed, and it returns only the model and
the stock firmware version. The serial number is per-unit private data, so it is
used to derive the model and then dropped. It never appears in the returned
value, in a log line or in an exception message, and no other device text does
either.

Only answers to this protocol are trusted. A CH340 bridge id is a hint shared by
several models; the model comes from a well-formed, checksum-valid reply.
"""

from __future__ import annotations

import logging
import re
import time
from dataclasses import dataclass
from typing import Protocol

logger = logging.getLogger(__name__)

MODEL_BIGME_F13 = "bigme_f13"
MODEL_BIGME_F7PRO = "bigme_f7pro"
MODEL_BIGME_F7 = "bigme_f7"

# Serial-number prefix -> model id. Order matters: "F7PRO" must be tested before
# "F7", which it also starts with.
_SERIAL_PREFIX_MODELS: tuple[tuple[str, str], ...] = (
    ("F7PRO", MODEL_BIGME_F7PRO),
    ("F13", MODEL_BIGME_F13),
    ("F7", MODEL_BIGME_F7),
)

PACKET_START = b"\xac\x5a"
CMD_IDENTIFY = 0x23
IDENTIFY_PAYLOAD = b"SN"

_HEADER_LEN = 5  # AC 5A cmd len_hi len_lo
# Identity replies are short ASCII strings (the F13's is 34 bytes). A declared
# length above this cannot be an identity reply, so the AC 5A that introduced it
# is treated as noise instead of waiting for up to 64 KiB that will never come.
_MAX_REPLY_PAYLOAD = 128
# Stock firmware versions look like "2.2.8". Anything outside this conservative
# shape is rejected rather than handed to a caller that may display it.
_FIRMWARE_VERSION_RE = re.compile(r"[0-9A-Za-z][0-9A-Za-z._-]{0,31}")

DEFAULT_TIMEOUT = 1.0  # seconds to wait for the reply
_READ_SLICE = 0.05  # per-read timeout, so the overall deadline is honoured


class SerialPort(Protocol):
    """The subset of an open ``serial.Serial`` that :func:`identify_stock` uses."""

    @property
    def timeout(self) -> float | None: ...

    @timeout.setter
    def timeout(self, value: float | None, /) -> None: ...

    def reset_input_buffer(self) -> None: ...

    def write(self, data: bytes, /) -> int | None: ...

    def flush(self) -> None: ...

    def read(self, size: int = 1, /) -> bytes: ...


@dataclass(frozen=True)
class StockIdentity:
    """What a stock frame says it is.

    ``model_id`` is one of :data:`MODEL_BIGME_F13`, :data:`MODEL_BIGME_F7PRO` or
    :data:`MODEL_BIGME_F7`, or ``None`` when the frame answered correctly but with
    a serial prefix this module does not recognise. ``firmware_version`` is the
    stock application version, e.g. ``"2.2.8"``.
    """

    model_id: str | None
    firmware_version: str


def _xor(data: bytes | bytearray) -> int:
    x = 0
    for b in data:
        x ^= b
    return x


def _packet(cmd: int, payload: bytes) -> bytes:
    body = PACKET_START + bytes([cmd]) + len(payload).to_bytes(2, "big") + payload
    return body + bytes([_xor(body)])


IDENTIFY_REQUEST = _packet(CMD_IDENTIFY, IDENTIFY_PAYLOAD)


def _model_for_serial(serial_number: str) -> str | None:
    return next((m for p, m in _SERIAL_PREFIX_MODELS if serial_number.startswith(p)), None)


def _parse_identity(payload: bytes) -> StockIdentity | None:
    """Decode an identity payload, or None if it is not exactly the expected shape.

    Never logs or raises with payload content: it carries the unit's serial.
    """
    if not payload or any(b < 0x20 or b > 0x7E for b in payload):
        logger.debug("stock identity: reply is not printable ASCII")
        return None
    fields = payload.decode("ascii").split(";")
    if fields[-1] != "":
        logger.debug("stock identity: reply is not ';'-terminated")
        return None
    values: dict[str, str] = {}
    for field in fields[:-1]:
        key, sep, value = field.partition(":")
        if not sep or not key or key in values:
            logger.debug("stock identity: reply has a malformed field")
            return None
        values[key] = value
    serial_number = values.get("SN")
    version = values.get("VR")
    if not fields[0].startswith("SN:") or not serial_number:
        logger.debug("stock identity: reply does not start with a serial number")
        return None
    if version is None or not _FIRMWARE_VERSION_RE.fullmatch(version):
        logger.debug("stock identity: reply has no well-formed firmware version")
        return None
    return StockIdentity(model_id=_model_for_serial(serial_number), firmware_version=version)


def _take_identity(buf: bytearray) -> tuple[bool, StockIdentity | None]:
    """Consume complete packets from the front of *buf* until an identity reply.

    Returns ``(True, identity)`` once a checksum-valid identity packet has been
    consumed, *identity* being None if its payload was malformed, and
    ``(False, None)`` while more bytes are needed.

    Bytes that cannot start a valid packet are dropped one at a time, so noise, a
    stray ``AC 5A``, a corrupt checksum or an implausible length all resynchronise
    on the next start marker. Valid packets for other commands, and a loopback
    echo of the request, are skipped. An incomplete packet is left in *buf* for
    the next read to finish.
    """
    while True:
        start = buf.find(PACKET_START)
        if start < 0:
            # Keep a trailing AC: it may be the first half of a split start marker.
            del buf[: len(buf) - 1 if buf.endswith(PACKET_START[:1]) else len(buf)]
            return False, None
        del buf[:start]
        if len(buf) < _HEADER_LEN:
            return False, None
        length = int.from_bytes(buf[3:5], "big")
        if length > _MAX_REPLY_PAYLOAD:
            logger.debug("stock identity: implausible packet length, resynchronising")
            del buf[:1]
            continue
        end = _HEADER_LEN + length
        if len(buf) < end + 1:
            return False, None
        if _xor(buf[:end]) != buf[end]:
            logger.debug("stock identity: packet checksum mismatch, resynchronising")
            del buf[:1]
            continue
        packet = bytes(buf[: end + 1])
        del buf[: end + 1]
        if packet == IDENTIFY_REQUEST:
            logger.debug("stock identity: skipped an echo of the request")
            continue
        if packet[2] != CMD_IDENTIFY:
            logger.debug("stock identity: skipped a 0x%02X packet", packet[2])
            continue
        payload = packet[_HEADER_LEN:end]
        return True, _parse_identity(payload)


def identify_stock(ser: SerialPort, timeout: float = DEFAULT_TIMEOUT) -> StockIdentity | None:
    """Ask a stock Bigme frame for its model and firmware version.

    *ser* is an already-open serial port at 115200 8N1, ideally opened without
    toggling DTR/RTS. This function neither opens nor closes it and restores its
    read timeout on return. It discards pending input, writes the single identity
    request and waits up to *timeout* seconds for a valid reply.

    Returns None when nothing valid arrives in time or the first checksum-valid
    identity reply is malformed: no frame, a frame not running stock firmware, or
    an unreadable answer. Serial I/O errors from *ser* propagate unchanged.
    """
    saved_timeout = ser.timeout
    try:
        ser.reset_input_buffer()
        ser.write(IDENTIFY_REQUEST)
        ser.flush()
        buf = bytearray()
        deadline = time.monotonic() + timeout
        while (left := deadline - time.monotonic()) > 0:
            ser.timeout = min(_READ_SLICE, left)
            chunk = ser.read(64)
            if not chunk:
                continue
            buf += chunk
            answered, identity = _take_identity(buf)
            if answered:
                return identity
        logger.debug("stock identity: no valid reply within %.2f s", timeout)
        return None
    finally:
        ser.timeout = saved_timeout
