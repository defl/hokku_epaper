"""Bigme F13: verified stock backups and a restricted, slot-1-only installer.

Stock 2.2.8 on the 8 MiB board is the only supported starting point. The
factory loader and slot 0 are never written. Installing is split into separate
operations; each one runs in its own BROM session, re-identifies the unit and
asks for its own confirmation:

``stage``
    Write slot 1 only. Resumable across sessions and bounded by a time budget.
    The sector holding the candidate's AWIH header is written last, and its
    first 512 B last of all, so a partly written candidate is never loadable.
``activate``
    Re-verify the loader, all of slot 0 and the whole candidate, then point the
    boot selection at slot 1. The only write that can start a Hokku image; it
    needs the exact artifact SHA-256, recorded or declared proof that this unit
    can be recovered without that image, and a separate gate for production.
``rescue_selector``
    Put the factory boot selection back from any state (torn, blank, slot 1),
    after verifying the loader and slot 0. Writes nothing else.
``restore``
    Erase only the sectors this host recorded writing, and only while their
    content can still be explained by that write.

A journal next to the backup records every slot 1 sector before it is touched,
so an interrupted session is resumed or undone without guessing. A command that
fails or loses contact stops the operation at once: no write is repeated until a
new session has read the affected sector back.
"""

from __future__ import annotations

import hashlib
import ipaddress
import json
import os
import re
import struct
import tempfile
import time
import zlib
from collections.abc import Callable
from datetime import datetime, timezone
from pathlib import Path
from weakref import WeakSet

from serial import Serial

from hokku.common.xr872.catch import hammer_sync
from hokku.common.xr872.flasher import ERASE_TYPE_4K, XR872Flasher
from hokku.common.xr872.identity import MODEL_BIGME_F13, identify_stock
from hokku.common.xr872.slots import (
    BL_SIZE,
    FDCM_ID,
    OTA_ADDR,
    OTA_SIZE,
    SEC,
    SLOT1_APP,
    SYSINFO_ADDR,
    build_fdcm,
    parse_cfg,
)

FLASH_BYTES = 8 * 1024 * 1024
JEDEC = bytes.fromhex("0b4017")
STORE = 0x500000
STORE_END = 0x505000  # guarded record, 8 KiB state, sysinfo and production config
READ_BLOCK = 65536
# sha256 of bin/xradio_v2/boot/xr872/boot_40M.bin in the CI-pinned SDK.
LOADER_SHA256 = "c3eec2f7352ea1649b7be44efd88a930ac0f272da926a6e38b866094149e1f2d"
TARGET = b"HOKKU_TARGET:bigme_f13;\0"
GUARDED = b"HOKKU_GUARDED:1;"
END = 0xFFFFFFFF
# AWIH IDs, in boot-chain order. Stock also loads a PSRAM section.
BOOT, APP, XIP, PSRAM = 0xA5FF5A00, 0xA5FE5A01, 0xA5FD5A02, 0xA5F65A09
WLAN = (0xA5FA5A05, 0xA5F95A06, 0xA5F85A07)
MAX_IMAGE = 0x17F000  # boot header img_max_size in KiB, including loader
# SDK image_init() ignores the boot header's OTA geometry below version 2.
MIN_BOOT_HEADER_VERSION = 2
BLANK = b"\xff" * SEC

STATE_NAME = "f13-state.json"
STAGED_NAME = "f13-staged.img"
GUARDED_IMAGE = "f13-guarded.img"
GUARDED_STORE = "f13-guarded.bin"
PRODUCTION_IMAGE = "f13-production.img"
DEMOTE_SOURCE = "f13-demote.bin"
DAILY = struct.pack("<I", 0xF13504FB)
# Independent BROM entries (mask-ROM catch with a port re-enumeration) the
# journal must hold before `activate --recovery catch`.
RECOVERY_PROOFS = 2
_CATCH_EVIDENCE = "stock-port-absent-rom"
_caught: WeakSet[XR872Flasher] = WeakSet()
DEFAULT_BUDGET = 90.0

# firmware/common/all/rescue_hatch.h
RESCUE_MAGIC = b"hokku:rescue:brom"
RESCUE_ACK = b"hokku:rescue:ok"
RESCUE_BANNER = b"hokku: rescue hatch open"

SELECTOR_TEXT = {
    "factory": "factory journal (slot 0, verified)",
    "slot0": "slot 0, verified",
    "slot1": "slot 1, verified",
    "blank": "blank",
    "invalid": "torn, unverified or unknown",
}
LOST = (
    "contact lost or command refused at {:#x}; that sector's state is unknown. "
    "Do not retry blindly: re-enter BROM and run status"
)

Report = Callable[[str], None]
Confirm = Callable[[str], bool]


def _sum16(data: memoryview) -> int:
    # AWIH adds little-endian halfwords; include an odd final byte.
    length = len(data) & ~1
    return (
        sum(v for (v,) in struct.iter_unpack("<H", data[:length]))
        + (data[-1] if length < len(data) else 0)
    ) & 0xFFFF


def _check_chain(image: bytes, *, factory: bool) -> bytes:
    ids = (BOOT, APP, XIP, PSRAM, *WLAN) if factory else (BOOT, APP, XIP, *WLAN)
    limit = MAX_IMAGE if factory else len(image)
    if limit > MAX_IMAGE or limit <= BL_SIZE or len(image) < limit:
        raise ValueError("Invalid F13 image length")
    view = memoryview(image)
    app = b""
    offset = 0
    for expected in ids:
        if offset % 512 or offset + 64 > limit:
            raise ValueError("Section outside image or misaligned")
        header = view[offset : offset + 64]
        magic, version, _, check, size, load, entry, stored, attr, nxt, sid = struct.unpack_from(
            "<4sIHH7I", header
        )
        if magic != b"AWIH" or sid != expected or _sum16(header) != 0xFFFF:
            raise ValueError(f"Bad AWIH header at {offset:#x}")
        end = offset + 64 + size
        if not size or size != stored or end > limit or attr != (2 if sid == XIP else 1):
            raise ValueError(f"Unexpected section size or attributes at {offset:#x}")
        payload = view[offset + 64 : end]
        if (check + _sum16(payload)) & 0xFFFF != 0xFFFF:
            raise ValueError(f"Section checksum mismatch at {offset:#x}")
        if sid == BOOT:
            if nxt != BL_SIZE or hashlib.sha256(payload).hexdigest() != LOADER_SHA256:
                raise ValueError("Unrecognised loader: need the stock 40 MHz XR872 loader")
            if factory and version < MIN_BOOT_HEADER_VERSION:
                raise ValueError("Factory boot header version below 2: OTA geometry not trusted")
            if factory and struct.unpack_from("<3I", header, 40) != (
                0x1000FF,
                OTA_ADDR,
                0xFFFF05FC,
            ):
                raise ValueError("Unexpected boot selector or compression layout")
        elif sid == APP:
            if (load, entry) != (0x201000, 0x201101) or nxt != (0x28000 if factory else 0x13000):
                raise ValueError("Unexpected SRAM entry or XIP placement")
            app = bytes(payload)
        if sid == WLAN[-1]:
            if nxt != END or (not factory and end != limit):
                raise ValueError("Invalid final section or trailing bytes")
        elif not end <= nxt < limit:
            raise ValueError("Broken or overlapping section chain")
        offset = nxt
    return app


def validate_image(image: bytes, *, trial: bool = False) -> None:
    """Check the whole update before a write. A trial is never an OTA artifact."""
    app = _check_chain(image, factory=False)
    mode = b"HOKKU_TRIAL:1;\0" if trial else b"HOKKU_TRIAL:0;\0"
    if (
        re.findall(rb"HOKKU_TARGET:[a-z0-9_]+;\0", image) != [TARGET]
        or re.findall(rb"HOKKU_TRIAL:[0-9]+;\0", image) != [mode]
        or TARGET not in app
        or mode not in app
        or (GUARDED in image and (not trial or GUARDED not in app))
    ):
        raise ValueError("Wrong board or build mode: expected a marked F13 image")


def _image_mode(image: bytes) -> str:
    if not image_is_trial(image):
        return "production"
    return "guarded" if GUARDED in image else "trial"


def image_is_trial(image: bytes) -> bool:
    """Validate *image* in either build mode; True for a ``HOKKU_TRIAL=1`` build."""
    trial = b"HOKKU_TRIAL:1;\0" in image
    validate_image(image, trial=trial)
    return trial


def require_artifact(image: bytes, sha256: str | None) -> str:
    """The image's SHA-256, if it is exactly the one the operator pinned."""
    digest = hashlib.sha256(image).hexdigest()
    if not sha256 or sha256.strip().lower() != digest:
        raise ValueError("Pin the exact artifact: --sha256 must be the image's full SHA-256")
    return digest


def _selector(sector: bytes) -> int:
    if len(sector) != OTA_SIZE or sector[:8] != build_fdcm(0)[:8]:
        raise ValueError("Unknown F13 boot journal")
    used = int.from_bytes(sector[8:132], "little")
    if used == 0 or used & (used + (used & -used)):
        raise ValueError("Malformed or exhausted boot journal")
    parsed = parse_cfg(sector)
    if not parsed or not parsed[1] or parsed[0] not in (0, 1):
        raise ValueError("No verified active slot")
    return parsed[0]


def selector_kind(sector: bytes, stock: bytes) -> str:
    """Classify a live boot-selection sector; see :data:`SELECTOR_TEXT`."""
    if sector == stock[OTA_ADDR:SLOT1_APP]:
        return "factory"
    if sector == b"\xff" * OTA_SIZE:
        return "blank"
    try:
        return f"slot{_selector(sector)}"
    except ValueError:
        return "invalid"


def validate_backup(stock: bytes) -> None:
    if len(stock) != FLASH_BYTES:
        raise ValueError("An F13 backup must cover the entire 8 MiB flash")
    app = _check_chain(stock, factory=True)
    if b"F13." not in app or b"=F13&" not in app or b"2.2.8" not in app:
        raise ValueError("Not a recognised F13 stock application")
    if _selector(stock[OTA_ADDR:SLOT1_APP]) != 0:
        raise ValueError("Only a factory unit booting slot 0 is supported")
    for lo, hi in ((SLOT1_APP, SYSINFO_ADDR), (STORE, STORE_END)):
        if stock.count(b"\xff", lo, hi) != hi - lo:
            raise ValueError(f"Factory data occupies reserved area {lo:#x}..{hi:#x}")


def _read(device: XR872Flasher, offset: int, size: int) -> bytes:
    data = device.read_sector(offset, size)
    if data is None or len(data) != size:
        raise OSError(f"Short flash read at {offset:#x}; nothing further written this session")
    return data


def check_device(device: XR872Flasher) -> None:
    if device.get_flash_jedec() != JEDEC:
        raise ValueError("Unexpected flash: not the supported F13 8 MiB part")


def backup(device: XR872Flasher, folder: Path, report: Report = print) -> None:
    """Never replace an existing backup or treat a partial read as complete."""
    check_device(device)
    folder.mkdir(mode=0o700, parents=True, exist_ok=False)
    hashes = []
    for n in (1, 2):
        name = folder / f"stock{n}.partial"
        with os.fdopen(os.open(name, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), "wb") as f:
            for offset in range(0, FLASH_BYTES, READ_BLOCK):
                if offset % (1024 * 1024) == 0:
                    report(f"Pass {n}/2: {offset // 1048576}/8 MiB")
                f.write(_read(device, offset, READ_BLOCK))
            f.flush()
            os.fsync(f.fileno())
        name.chmod(0o400)
        hashes.append(hashlib.sha256(name.read_bytes()).digest())
    if hashes[0] != hashes[1]:
        raise ValueError("Reads differ; keep the captures private and do not flash")
    for n in (1, 2):
        (folder / f"stock{n}.partial").rename(folder / f"stock{n}.bin")
    (folder / "sha256").write_text(hashes[0].hex() + "\n", encoding="ascii")
    report("Both full reads match. Keep a second protected copy off this computer.")


def load_backup(folder: Path) -> bytes:
    image = (folder / "stock1.bin").read_bytes()
    if image != (folder / "stock2.bin").read_bytes():
        raise ValueError("Factory copies disagree")
    validate_backup(image)
    return image


# ── Host journal ─────────────────────────────────────────────────────────────


def _write_private(path: Path, data: bytes) -> None:
    """Atomically replace *path* (0600) and make the rename durable."""
    # Never truncate a predictable, possibly linked or world-readable stale
    # temporary file. Some snapshots contain the owner's network credentials.
    fd, name = tempfile.mkstemp(dir=path.parent, prefix=path.name + ".")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(name, path)
    finally:
        Path(name).unlink(missing_ok=True)
    directory_flag = getattr(os, "O_DIRECTORY", None)
    if directory_flag is not None:
        fd = os.open(path.parent, os.O_RDONLY | directory_flag)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


def load_state(folder: Path, stock: bytes) -> dict:
    """The installer journal for this backup (a fresh one if none exists)."""
    backup_sha = hashlib.sha256(stock).hexdigest()
    path = folder / STATE_NAME
    if not path.exists():
        return {
            "backup": backup_sha,
            "recovery": [],
            "stage": None,
            "selector": None,
            "production": False,
        }
    state = json.loads(path.read_text(encoding="ascii"))
    if state.get("backup") != backup_sha:
        raise ValueError(f"{STATE_NAME} belongs to a different backup; not using it")
    return state


def _save_state(folder: Path, state: dict) -> None:
    _write_private(folder / STATE_NAME, json.dumps(state, sort_keys=True).encode("ascii"))


def _staged_image(folder: Path, stage: dict, image: bytes | None = None) -> bytes:
    """The bytes recorded as staged: the journal's copy, else a matching *image*."""
    path = folder / STAGED_NAME
    for data in (path.read_bytes() if path.exists() else None, image):
        if data is not None and hashlib.sha256(data).hexdigest() == stage["image"]:
            return data
    raise ValueError(
        f"The staged image {stage['image'][:16]}… is not available; pass that exact file with --image"
    )


def record_entry(
    device: XR872Flasher, folder: Path, stock: bytes, entry: str, report: Report = print
) -> None:
    """Record a verified entry. A fresh, observed catch is consumable only once."""
    state = load_state(folder, stock)
    record = {"entry": entry, "at": datetime.now(timezone.utc).isoformat()}
    if entry == "catch":
        if device not in _caught:
            raise ValueError("No fresh stock-to-ROM catch with observed port disappearance")
        _caught.remove(device)
        _identify(device, stock, report)
        _compare(
            device, SYSINFO_ADDR, stock[SYSINFO_ADDR : SYSINFO_ADDR + SEC], "Stock settings", report
        )
        record["evidence"] = _CATCH_EVIDENCE
    elif entry == "rescue":
        _identify_session(device, stock, state, report)
    else:
        raise ValueError("Unknown entry method")
    state["recovery"].append(record)
    _save_state(folder, state)
    count = sum(r["entry"] == entry for r in state["recovery"])
    report(f"Journal: {entry} entry #{count} recorded (flash part and loader verified)")


def catch_count(state: dict) -> int:
    # Older records counted any serial error as a disconnect. Keep, but don't trust them.
    return len(
        {
            r["at"]
            for r in state["recovery"]
            if r["entry"] == "catch" and r.get("evidence") == _CATCH_EVIDENCE and r.get("at")
        }
    )


def recovery_proof(state: dict, recovery: str) -> str:
    if recovery == "external":
        return "external-recovery-tested-twice"
    if recovery != "catch":
        raise ValueError("--recovery must be catch or external")
    count = catch_count(state)
    if count < RECOVERY_PROOFS:
        raise ValueError(
            f"Recovery not proven: {count} of {RECOVERY_PROOFS} recorded mask-ROM "
            "catches (--entry catch, with an unplug/replug)"
        )
    return "recovery-proven"


# ── Device primitives ────────────────────────────────────────────────────────


def _scan(
    device: XR872Flasher, address: int, expected: bytes, label: str, report: Report
) -> list[int]:
    """Offsets of the sectors that differ; progress at most at each quarter."""
    bad: list[int] = []
    total = len(expected)
    step = total // 4 if total >= 4 * READ_BLOCK else 0
    mark = step
    for pos in range(0, total, READ_BLOCK):
        block = expected[pos : pos + READ_BLOCK]
        got = _read(device, address + pos, len(block))
        if got != block:
            bad += [
                pos + i for i in range(0, len(block), SEC) if got[i : i + SEC] != block[i : i + SEC]
            ]
        done = pos + len(block)
        if step and mark <= done < total:
            report(f"  {label}: {done * 100 // total}% read")
            mark += step
    return bad


def _compare(
    device: XR872Flasher, address: int, expected: bytes, label: str, report: Report
) -> None:
    bad = _scan(device, address, expected, label, report)
    if bad:
        raise ValueError(
            f"{label} differs from the expected bytes at {address + bad[0]:#x}; stopped"
        )


def _writable(address: int, size: int) -> None:
    if (
        size != SEC
        or address % SEC
        or not (
            address == OTA_ADDR
            or SLOT1_APP <= address < SYSINFO_ADDR
            or STORE <= address < STORE_END
        )
    ):
        raise ValueError(f"Refusing a write outside the F13 installer ranges at {address:#x}")


def _erase(device: XR872Flasher, address: int) -> None:
    _writable(address, SEC)
    if not device.erase_flash(address, ERASE_TYPE_4K):
        raise OSError("Erase: " + LOST.format(address))
    if _read(device, address, SEC) != BLANK:
        raise ValueError(f"Sector {address:#x} is not blank after erase; stopped")


def _program(device: XR872Flasher, address: int, data: bytes) -> None:
    """Program one erased sector, its first 512 B last, then read it back.

    In slot 1's first sector those 512 B hold the candidate's AWIH header: the
    rest of the sector is read back before the header is written."""
    _writable(address, len(data))
    for pos, size in ((512, SEC - 512), (0, 512)):
        chunk = data[pos : pos + size]
        if chunk.count(b"\xff") == size:
            continue
        if pos == 0 and address == SLOT1_APP and _read(device, address, SEC)[512:] != data[512:]:
            raise ValueError(f"Readback mismatch at {address + 512:#x}; header not written")
        if not device.write_sector(address + pos, chunk):
            raise OSError("Write: " + LOST.format(address + pos))
    if _read(device, address, SEC) != data:
        raise ValueError(f"Readback mismatch at {address:#x}; stopped")


def _replace_sector(
    device: XR872Flasher, address: int, data: bytes, current: bytes | None = None
) -> None:
    if (_read(device, address, SEC) if current is None else current) != BLANK:
        _erase(device, address)
    _program(device, address, data)


def _consistent(current: bytes, target: bytes) -> bool:
    """Could *current* be left by an interrupted erase or program of *target*?
    Programming only clears bits and erasing only sets them, so on the way to
    *target* a 0 bit of it may still read 1, but a 1 bit of it never reads 0."""
    want = int.from_bytes(target, "big")
    return int.from_bytes(current, "big") & want == want


def _identify(device: XR872Flasher, stock: bytes, report: Report) -> bytes:
    """Per-session identity: flash part, loader and slot 0's first sector.
    Returns the live boot-selection sector."""
    check_device(device)
    _compare(device, 0, stock[:BL_SIZE], "Loader", report)
    _compare(device, BL_SIZE, stock[BL_SIZE : BL_SIZE + SEC], "Stock slot 0 header", report)
    if _read(device, SYSINFO_ADDR, SEC) != stock[SYSINFO_ADDR : SYSINFO_ADDR + SEC]:
        report(
            f"Note: stock settings {SEC} B at {SYSINFO_ADDR:#x} changed since the backup (never written here)"
        )
    return _read(device, OTA_ADDR, OTA_SIZE)


def _may_have_ota(state: dict) -> bool:
    stage = state["stage"]
    return bool(
        state["production"]
        and stage
        and not stage["trial"]
        and state.get("activated") == stage["image"]
        and state["selector"] == "slot1"
    )


def _identify_session(device: XR872Flasher, stock: bytes, state: dict, report: Report) -> bytes:
    """A wireless update can change either app without updating the host journal."""
    if state.get("paired") or state.get("transition") or _may_have_ota(state):
        return _identify_owner(device, stock, report)
    return _identify(device, stock, report)


def _identify_owner(device: XR872Flasher, stock: bytes, report: Report) -> bytes:
    check_device(device)
    _compare(device, 0, stock[:BL_SIZE], "Factory loader", report)
    _compare(
        device,
        SYSINFO_ADDR,
        stock[SYSINFO_ADDR : SYSINFO_ADDR + SEC],
        "Factory identity sector",
        report,
    )
    return _read(device, OTA_ADDR, OTA_SIZE)


def _recheck_owner(device: XR872Flasher, stock: bytes, selector: bytes, report: Report) -> None:
    """Re-bind a write to this unit after an unbounded operator prompt."""
    if _identify_owner(device, stock, report) != selector:
        raise ValueError("Boot selection changed during this session; nothing written")


def _verify_fallback(device: XR872Flasher, stock: bytes, report: Report) -> None:
    _compare(device, 0, stock[:BL_SIZE], "Loader", report)
    _compare(device, BL_SIZE, stock[BL_SIZE:MAX_IMAGE], "Stock slot 0", report)


def _fresh_contact(device: XR872Flasher, selector: bytes) -> None:
    """Immediately before a write: the same part answers, the selection is unchanged."""
    check_device(device)
    if _read(device, OTA_ADDR, OTA_SIZE) != selector:
        raise ValueError("Boot selection changed during this session; nothing written")


def _chain(image: bytes) -> bytes:
    chain = image[BL_SIZE:]
    return chain + b"\xff" * (-len(chain) % SEC)


def _fdcm_records(data: bytes, size: int, label: str) -> list[bytes]:
    """Check the whole allocation, including the bitmap and unowned tail."""
    bitmap_size = (len(data) - 9) // (8 * size + 1) + 1
    if struct.unpack_from("<IHH", data) != (FDCM_ID, bitmap_size, size):
        raise ValueError(f"Missing production {label}")
    bits = 8 * bitmap_size
    bitmap = int.from_bytes(data[8 : 8 + bitmap_size], "little")
    used = bits - bin(bitmap).count("1")
    end = 8 + bitmap_size + size * used
    if (
        not used
        or bitmap != (1 << bits) - (1 << used)
        or end > len(data)
        or data.count(b"\xff", end) != len(data) - end
    ):
        raise ValueError(f"Invalid {label} journal")
    return [data[i : i + size] for i in range(8 + bitmap_size, end, size)]


def _check_runtime(record: bytes) -> None:
    if (
        struct.unpack_from("<II", record) != (0x48535354, 1)
        or zlib.crc32(record[:56]) != struct.unpack_from("<I", record, 56)[0]
        or record[52] > 2
        or record[53] > 2
    ):
        raise ValueError("Invalid production confirmation record")


def _runtime_record(data: bytes) -> bytes:
    record = _fdcm_records(data, 64, "runtime state")[-1]
    _check_runtime(record)
    return record


def _guard_id(data: bytes) -> str:
    # Explicit provisioning zeros bytes 70:168 only. Bind the surviving header
    # and original CRC at promotion; never copy credentials into the journal.
    return hashlib.sha256(data[:70] + data[168:172]).hexdigest()


def _valid_guarded_url(url: bytes) -> bool:
    match = re.fullmatch(rb"http://([0-9.]+)(?::([1-9][0-9]{0,4}))?/hokku/screen/", url)
    if not match or int(match[2] or b"80") > 65535:
        return False
    try:
        a, b, _, _ = ipaddress.IPv4Address(match[1].decode("ascii")).packed
    except ipaddress.AddressValueError:
        return False
    return a == 10 or (a == 172 and 16 <= b <= 31) or (a == 192 and b == 168)


def _validate_guarded_store(data: bytes) -> None:
    """Mirror join_record.h, f13_url.h and guarded.c's installed DAILY mode."""
    if (
        len(data) != STORE_END - STORE
        or data[:5] != b"F13J\x01"
        or zlib.crc32(data[:168]) != struct.unpack_from("<I", data, 168)[0]
        or not _valid_guarded_url(data[6 : 6 + data[5]])
        or not 1 <= data[70] <= 32
        or not 8 <= data[71] <= 63
        or any(
            b"\0" in field[:n] or any(field[n:])
            for field, n in (
                (data[6:70], data[5]),
                (data[72:104], data[70]),
                (data[104:168], data[71]),
            )
        )
        or data[172:SEC] != BLANK[172:]
        or data[SEC : SEC + 4] != DAILY
        or data.count(b"\xff", SEC + 4) != len(data) - SEC - 4
    ):
        raise ValueError(
            "Expected intact guarded credentials, DAILY mode and otherwise erased store"
        )


def _guarded_snapshot(folder: Path, state: dict) -> bytes:
    snapshot = state.get("guarded_backup")
    if not snapshot or not snapshot.get("store"):
        raise ValueError("Missing journalled guarded snapshot")
    data = (folder / GUARDED_STORE).read_bytes()
    require_artifact(data, snapshot["store"])
    _validate_guarded_store(data)
    if _guard_id(data) != state.get("guard_id"):
        raise ValueError("Guarded settings do not match this promotion")
    return data


def _discard_snapshots(folder: Path) -> None:
    for name in (GUARDED_IMAGE, GUARDED_STORE, PRODUCTION_IMAGE):
        (folder / name).unlink(missing_ok=True)


def _guarded_installation(state: dict, image: bytes) -> None:
    """Older guarded journals predate `activated`; never infer ownership from flash alone."""
    stage = state["stage"]
    count = len(_chain(image)) // SEC
    if (
        not stage
        or not stage.get("guarded")
        or not stage["trial"]
        or not state["production"]
        or state.get("activated", stage["image"]) != stage["image"]
        or stage["image"] != hashlib.sha256(image).hexdigest()
        or stage["sectors"] != count
        or stage["done"] != list(range(count))
        or state.get("paired")
        or state.get("promoted")
    ):
        raise ValueError("Missing complete persistent guarded installation journal")


def _partial_payload(data: bytes, expected: bytes) -> bool:
    """Recognize an interrupted sequential program, not arbitrary extra records."""
    if data == expected:
        return True
    n = next(i for i, byte in enumerate(data) if byte != expected[i])
    return data[n] & expected[n] == expected[n] and data.count(b"\xff", n + 1) == len(data) - n - 1


def _initial_config(guard: bytes) -> bytes:
    """The only possible first config payload at STARTED (provision.c:persist)."""
    return struct.pack(
        "<II128s64sBB16s16s16s6x",
        0x484B4347,
        2,
        guard[6:70],
        b"bigme-f13",
        1,
        0,
        b"",
        b"",
        b"255.255.255.0",
    )


def _check_migration_destinations(
    sysinfo: bytes, config: bytes, original: bytes, marker: int
) -> None:
    """Only an in-flight import can redo a torn destination, never a replacement."""
    # SDK sysinfo.h (236 bytes): sta starts at byte 12; length follows
    # the SSID, and the SDK adds one more PSK terminator than F13J.
    station = original[72:104] + original[70:71] + original[104:168] + b"\0"
    # sysinfo_default(): DHCP, STA, no AP credentials and a fixed AP subnet.
    # Only the six-byte chip MAC is not known from the guarded record.
    netif = bytes(114) + bytes.fromhex("c0a83301 ffffff00 c0a83301")
    started = marker == 0xFE
    committed = marker == 0xFC
    if marker not in (0xFF, 0xFE, 0xFC):
        raise ValueError("Cannot restore skipped, retiring or retired credentials")
    migrated = False
    if sysinfo != BLANK:
        records = _fdcm_records(sysinfo, 236, "sysinfo")
        for record in records:
            header = bytes(4) + b"\x01" + record[5:11] + b"\0"
            default = header + bytes(98) + netif
            migrated = record == header + station + netif
            if record == default:
                continue
            # SDK saves defaults before import and during STARTED replay.
            # The bitmap advances first, so even a successful replay may
            # retain torn earlier generations. Only the last is live.
            if marker == 0xFF or not (
                migrated
                or _partial_payload(record, header + station + netif)
                or _partial_payload(record, default)
            ):
                raise ValueError("Unexpected or replaced production station")
    if marker == 0xFF and config != BLANK:
        raise ValueError("Unexpected data before guarded migration")
    if committed and (not migrated or config == BLANK):
        raise ValueError("Incomplete committed migration")
    if config != BLANK:
        if not migrated:
            raise ValueError("Config without a matching migrated station")
        initial = _initial_config(original)
        if started:
            # ROM FDCM writes header, then bitmap, then payload. A retry
            # erases this sector; only bits from this one record may exist.
            first = (struct.pack("<IHH", FDCM_ID, 2, 256) + b"\xfe\xff" + initial).ljust(
                SEC, b"\xff"
            )
            if not _partial_payload(config, first):
                raise ValueError("Unrecognised interrupted config migration")
        else:
            for cfg in _fdcm_records(config, 256, "config"):
                # Firmware may accept a new screen name from the server.
                name = cfg[136:200].rstrip(b"\0")
                if (
                    cfg[:136] != initial[:136]
                    or cfg[200:] != initial[200:]
                    or name.strip() != name
                    or not re.fullmatch(rb"[a-zA-Z0-9 _.'()-]{1,63}", name)
                ):
                    raise ValueError("Unexpected or replaced production config")


def _check_production_store(
    data: bytes, state: dict, original: bytes | None = None, *, reverting: bool = False
) -> None:
    """Recognize firmware-owned records without mutating them."""
    guard = data[:SEC]
    runtime = data[SEC : 3 * SEC]
    sysinfo = data[3 * SEC : 4 * SEC]
    config = data[4 * SEC :]
    if state.get("promoted"):
        # Explicit replacement retires the old fields monotonically. Even
        # partial retirement permanently disqualifies this backup for return.
        marker = guard[0x100]
        if (
            _guard_id(guard) != state.get("guard_id")
            or marker not in (0xFF, 0xFE, 0xFD, 0xFC, 0xF8, 0xF0)
            or guard[172:0x100] != BLANK[172:0x100]
            or guard[0x101:] != BLANK[0x101:]
            or (
                marker >= 0xFC
                and zlib.crc32(guard[:168]) != struct.unpack_from("<I", guard, 168)[0]
            )
            or (marker == 0xF0 and any(guard[70:168]))
            or (marker in (0xFC, 0xF8, 0xF0) and (config == BLANK or sysinfo == BLANK))
        ):
            raise ValueError("Unrecognised guarded migration or retirement")
        if original is not None:
            # This promotion started with both destinations known blank.
            # SKIPPED implies another writer, not a torn import.
            if marker == 0xFD or (marker in (0xFF, 0xFE) and runtime != original[SEC : 3 * SEC]):
                raise ValueError("Unexpected data before migration committed")
            if marker >= 0xFC and guard[:172] != original[:172]:
                raise ValueError("Changed guarded credentials")
            if marker == 0xF8 and not _consistent(original[70:168], guard[70:168]):
                raise ValueError("Invalid partial credential retirement")
            if reverting or marker in (0xFF, 0xFE, 0xFC):
                _check_migration_destinations(sysinfo, config, original, marker)
                # Both destinations have been checked above, including the
                # tightly bounded torn payloads that STARTED can redo.
                sysinfo = config = BLANK
    elif guard != BLANK:
        raise ValueError("Unexpected production data in the guarded sector")
    if runtime != BLANK * 2 and not (
        state.get("promoted") and runtime == DAILY.ljust(2 * SEC, b"\xff")
    ):
        for record in _fdcm_records(runtime, 64, "runtime state"):
            _check_runtime(record)
            if reverting and (record[52] or record[53] == 1):
                raise ValueError("Unexpected paired runtime state")
    if sysinfo != BLANK:
        si = _fdcm_records(sysinfo, 236, "sysinfo")[-1]
        if si[11] or si[44] > 32 or b"\0" in si[12 : 12 + si[44]]:
            raise ValueError("Incomplete production sysinfo")
        if si[44] and (b"\0" in si[45:53] or b"\0" not in si[45:109]):
            raise ValueError("Incomplete production station")
        if original is not None and not si[44]:
            raise ValueError("Missing replacement station")
    if config != BLANK:
        cfg = _fdcm_records(config, 256, "config")[-1]
        if (
            struct.unpack_from("<II", cfg) != (0x484B4347, 2)
            or cfg[200] > 1
            or cfg[201] > 2
            or any(
                b"\0" not in cfg[i:j]
                for i, j in ((8, 136), (136, 200), (202, 218), (218, 234), (234, 250))
            )
        ):
            raise ValueError("Invalid production config")


def _check_refresh(state: dict, digest: str, store: bytes) -> None:
    """A refresh inherits the previous activation's settings, not its activation."""
    refresh = state["refresh"]
    if (
        not state["production"]
        or not state.get("activated")
        or refresh.get("prior") != state["activated"]
        or refresh.get("digest") != digest
        or refresh.get("store") != hashlib.sha256(store).hexdigest()
    ):
        raise ValueError("Production history or private settings changed since refresh")


def _require_bootstrap(state: dict) -> None:
    if state.get("transition") or state.get("paired"):
        raise ValueError("Finish the slot transition or reconstruct factory slot 0 first")


def _require_slot0(kind: str) -> None:
    if kind not in ("factory", "slot0"):
        raise ValueError(
            f"Boot selection is {SELECTOR_TEXT[kind]}, not slot 0: run rescue-selector, "
            "cold boot stock, then try again"
        )


# ── Operations ───────────────────────────────────────────────────────────────


def status(device: XR872Flasher, folder: Path, stock: bytes, report: Report = print) -> str:
    """Read-only summary of the live unit and the journal. Returns the selector kind."""
    state = load_state(folder, stock)
    kind = selector_kind(_identify_session(device, stock, state, report), stock)
    paired = state.get("paired") or state.get("transition")
    check_ota = paired or _may_have_ota(state)
    if check_ota:
        head0 = _read(device, BL_SIZE, SEC)
        what = "blank" if head0 == BLANK else "occupied (image not verified)"
        report(f"Loader and factory identity match. Slot 0 first sector: {what}")
        if not paired and head0 != stock[BL_SIZE : BL_SIZE + SEC]:
            report("Slot 0 header differs from stock. After wireless update, run adopt-ota.")
    else:
        report("Flash part, loader and slot 0 header match the backup")
    label = SELECTOR_TEXT["slot0" if check_ota and kind == "factory" else kind]
    report(f"Boot selection {OTA_SIZE} B at {OTA_ADDR:#x}: {label}")
    head = _read(device, SLOT1_APP, SEC)
    stage = state["stage"]
    staged = (folder / STAGED_NAME).read_bytes() if (folder / STAGED_NAME).exists() else b""
    if head == BLANK:
        what = "blank (slot 1 cannot load)"
    elif (
        stage
        and hashlib.sha256(staged).hexdigest() == stage["image"]
        and head == _chain(staged)[:SEC]
    ):
        what = f"header of the staged image {stage['image'][:16]}…"
    else:
        what = "content not recorded by this host"
    report(f"Slot 1 first sector at {SLOT1_APP:#x}: {what}")
    store = _read(device, STORE, STORE_END - STORE)
    used = sum(store[i : i + SEC] != BLANK for i in range(0, len(store), SEC))
    report(f"Private store {STORE_END - STORE} B at {STORE:#x}: {used} sector(s) in use")
    if check_ota:
        try:
            record = _runtime_record(store[SEC : 3 * SEC])
        except ValueError as exc:
            report(f"Runtime confirmation unavailable: {exc}")
        else:
            report(
                f"Runtime: confirmed slot {record[53] - 1}, pending slot {record[52] - 1} (-1: none)"
            )
    _report_journal(state, report)
    return kind


def _report_journal(state: dict, report: Report) -> None:
    stage = state["stage"]
    if stage:
        mode = "guarded" if stage.get("guarded") else ("trial" if stage["trial"] else "production")
        report(
            f"Journal: {mode} image {stage['image'][:16]}… staged, "
            f"{len(stage['done'])}/{stage['sectors']} sectors verified"
        )
    else:
        report("Journal: no staged image")
    report(f"Journal: {catch_count(state)} recorded mask-ROM catch(es); need {RECOVERY_PROOFS}")
    if state["production"]:
        report("Journal: a production image was activated; restore may clear the private store")
    if state.get("transition"):
        operation = state["transition"]["op"]
        alternative = " or demote to the saved guarded build" if operation == "promote" else ""
        report(f"Interrupted {operation}; resume the pinned operation{alternative}")
    elif state.get("paired"):
        report("A/B enabled: reconstruct factory slot 0 before attempting a stock return")
    elif state.get("refresh"):
        report("Refreshed production staged; activate separately from stock.")
    if state["selector"] in ("writing-slot0", "writing-slot1", "writing-factory"):
        report("Journal: a boot-selection write was interrupted; check the live state with status")


def inspect(
    folder: Path,
    stock: bytes,
    image: bytes | None = None,
    sha256: str | None = None,
    report: Report = print,
) -> None:
    """Offline: the journal and, if given, what staging *image* would write."""
    _report_journal(load_state(folder, stock), report)
    if image is None:
        return
    mode = _image_mode(image)
    report(f"Image: {mode} build, {len(image)} B, SHA-256 {hashlib.sha256(image).hexdigest()}")
    if sha256:
        require_artifact(image, sha256)
        report("Image matches --sha256")
    chain = _chain(image)
    report(
        f"Stage would write {len(chain)} B ({len(chain) // SEC} sectors) at "
        f"{SLOT1_APP:#x}..{SLOT1_APP + len(chain):#x}, header sector last"
    )


def stage(
    device: XR872Flasher,
    folder: Path,
    stock: bytes,
    image: bytes,
    sha256: str | None,
    *,
    confirm: Confirm,
    report: Report = print,
    budget: float = DEFAULT_BUDGET,
    clock: Callable[[], float] = time.monotonic,
) -> bool:
    """Write the candidate into slot 1; returns True once all of it is verified.

    Never touches the boot selection. Stops cleanly when *budget* seconds of
    writing have passed; run it again to continue."""
    mode = _image_mode(image)
    digest = require_artifact(image, sha256)
    state = load_state(folder, stock)
    _require_bootstrap(state)
    selector = _identify(device, stock, report)
    _require_slot0(selector_kind(selector, stock))
    chain = _chain(image)
    count = len(chain) // SEC
    st = state["stage"]
    if st is not None and st["image"] != digest:
        raise ValueError(
            f"Slot 1 holds another staged image {st['image'][:16]}…: run restore first"
        )
    if st is None:
        st = {
            "image": digest,
            "trial": mode != "production",
            "sectors": count,
            "touched": [],
            "done": [],
        }
        if mode == "guarded":
            st["guarded"] = True
    done, touched = set(st["done"]), set(st["touched"])
    report(f"Slot 1: {mode} image {len(image)} B, SHA-256 {digest}")
    report(
        f"  write {len(chain)} B ({count} sectors) at {SLOT1_APP:#x}..{SLOT1_APP + len(chain):#x}; "
        f"header sector {SLOT1_APP:#x} last"
    )
    report(
        f"  untouched: loader, stock slot 0, boot selection at {OTA_ADDR:#x}, stock settings, "
        "pictures, private store"
    )
    report(f"  journal: {len(done)}/{count} sectors already verified")
    if len(done) == count:
        report("Staging complete. Next: activate, in a new session.")
        return True
    if not confirm("stage"):
        return False
    _fresh_contact(device, selector)
    if state["stage"] is None:
        _write_private(folder / STAGED_NAME, image)
        state["stage"] = st
        _save_state(folder, state)

    def save() -> None:
        st["done"], st["touched"] = sorted(done), sorted(touched)
        _save_state(folder, state)

    # A complete header may only exist on the device when everything after it
    # is verified: remove a stale or torn one before touching anything else.
    head = _read(device, SLOT1_APP, SEC)
    if head != BLANK and done != set(range(1, count)):
        if 0 not in touched or not _consistent(head, chain[:SEC]):
            raise ValueError(f"Unrecorded data in slot 1 at {SLOT1_APP:#x}; not erasing it")
        done.discard(0)
        save()
        _erase(device, SLOT1_APP)
    start = clock()
    step = max(1, count // 4)
    for n, index in enumerate([*range(1, count), 0], 1):
        if index in done:
            continue
        if clock() - start > budget:
            report(f"Budget of {budget:.0f} s used: {len(done)}/{count} sectors verified.")
            report("Stopped at a sector boundary. Run stage again in a new session.")
            return False
        address = SLOT1_APP + index * SEC
        want = chain[index * SEC : (index + 1) * SEC]
        current = _read(device, address, SEC)
        if current != want:
            if current != BLANK and (index not in touched or not _consistent(current, want)):
                raise ValueError(f"Unrecorded data in slot 1 at {address:#x}; not erasing it")
            touched.add(index)
            save()
            _replace_sector(device, address, want, current)
        done.add(index)
        save()
        if n % step == 0 and n < count:
            report(f"  slot 1: {len(done)}/{count} sectors verified")
    report(f"Staging complete: {count} sectors verified one by one; boot selection unchanged.")
    report("Next: activate, in a new session.")
    return True


def activate(
    device: XR872Flasher,
    folder: Path,
    stock: bytes,
    image: bytes,
    sha256: str | None,
    *,
    recovery: str,
    production_from_stock: bool = False,
    dry_run: bool = False,
    confirm: Confirm,
    report: Report = print,
) -> bool:
    """Point the boot selection at a fully staged and re-verified slot 1."""
    mode = _image_mode(image)
    digest = require_artifact(image, sha256)
    state = load_state(folder, stock)
    _require_bootstrap(state)
    st = state["stage"]
    if st is None or st["image"] != digest:
        raise ValueError("This image is not the staged one: run stage first")
    chain = _chain(image)
    count = len(chain) // SEC
    if (
        st["sectors"] != count
        or st["done"] != list(range(count))
        or st["trial"] != (mode != "production")
        or bool(st.get("guarded")) != (mode == "guarded")
    ):
        raise ValueError(f"Staging incomplete ({len(st['done'])}/{count} sectors): run stage again")
    persistent = mode != "trial"
    if persistent and not production_from_stock and not dry_run:
        raise ValueError(
            "Production activation from stock is a separate gate (--production-from-stock); "
            "prove a trial image first"
        )
    proof = None if dry_run else recovery_proof(state, recovery)
    if load_backup(folder) != stock:
        raise ValueError("Backup mismatch")
    selector = _identify_owner(device, stock, report)
    _require_slot0(selector_kind(selector, stock))
    store = b""
    if persistent:
        chain = chain.ljust(MAX_IMAGE - BL_SIZE, b"\xff")
    report(
        f"Verify: loader {BL_SIZE} B at 0x0, stock slot 0 {MAX_IMAGE - BL_SIZE} B at {BL_SIZE:#x}"
    )
    report(f"Verify: {mode} candidate {len(chain)} B at {SLOT1_APP:#x}, SHA-256 {digest}")
    report(f"Then write: boot selection {OTA_SIZE} B at {OTA_ADDR:#x} -> slot 1 verified")
    if mode == "guarded":
        report("Guarded: may persist Wi-Fi and schedule slot 1 timer wakes. No OTA.")
    elif mode == "trial":
        report("The trial must select slot 0 again in its SRAM startup; a later reset boots stock.")
    else:
        report(
            f"Production confirms itself and uses {STORE_END - STORE} B at {STORE:#x} "
            "for config, state and Wi-Fi."
        )
    _compare(device, BL_SIZE, stock[BL_SIZE:MAX_IMAGE], "Stock slot 0", report)
    prompt = f"activate-{mode}"
    if persistent:
        store = _read(device, STORE, STORE_END - STORE)
        if mode == "guarded" and state["production"]:
            _guarded_installation(state, image)
            _validate_guarded_store(store)
            prompt = "reactivate-guarded"
            report("Guarded DAILY intact. Cold boot to idle; repeat wakecheck and install.")
        elif mode == "production" and state.get("refresh"):
            _check_refresh(state, digest, store)
            original = _guarded_snapshot(folder, state) if state.get("promoted") else None
            _check_production_store(store, state, original)
        elif mode == "production" and state["production"] and state.get("activated") == digest:
            original = _guarded_snapshot(folder, state) if state.get("guarded_backup") else None
            _check_production_store(store, state, original)
        elif mode == "production" and state.get("promoted"):
            if store != _guarded_snapshot(folder, state):
                raise ValueError("Guarded settings changed since promotion")
        elif store != stock[STORE:STORE_END]:
            raise ValueError("Reserved production store differs from the factory backup")
    bad = _scan(device, SLOT1_APP, chain, "Candidate", report)
    if bad:
        if persistent:
            raise ValueError(f"Slot 1 differs from the staged image at {SLOT1_APP + bad[0]:#x}")
        if not dry_run and confirm("record-staging-mismatch"):
            st["done"] = sorted(set(st["done"]) - {pos // SEC for pos in bad})
            _save_state(folder, state)
        raise ValueError(
            f"Slot 1 differs from the staged image at {SLOT1_APP + bad[0]:#x} ({len(bad)} sector(s)); "
            "boot selection unchanged. Run stage again"
        )
    if proof is None:
        _fresh_contact(device, selector)
        report("Dry run: activation checks passed; no recovery proof recorded or writes made.")
        return False
    if not confirm(proof) or not confirm(prompt):
        return False
    _recheck_owner(device, stock, selector, report)
    if persistent and _read(device, STORE, STORE_END - STORE) != store:
        raise ValueError("Private settings changed during activation")
    state["selector"] = "writing-slot1"
    state["production"] = state["production"] or persistent
    if persistent:
        state["activated"] = digest
        state.pop("refresh", None)
    _save_state(folder, state)
    _replace_sector(device, OTA_ADDR, build_fdcm(1).ljust(OTA_SIZE, b"\xff"))
    state["selector"] = "slot1"
    _save_state(folder, state)
    report("Boot selection now slot 1, read back. Cold boot with the power button and watch UART;")
    report("if it does not come up, use --entry rescue, then rescue-selector.")
    return True


def rescue_selector(
    device: XR872Flasher,
    folder: Path,
    stock: bytes,
    *,
    confirm: Confirm,
    report: Report = print,
) -> bool:
    """Write the backup's factory boot selection, and nothing else."""
    state = load_state(folder, stock)
    _require_bootstrap(state)
    selector = _identify(device, stock, report)
    kind = selector_kind(selector, stock)
    report(f"Boot selection {OTA_SIZE} B at {OTA_ADDR:#x}: {SELECTOR_TEXT[kind]}")
    if kind in ("factory", "slot0"):
        report("Stock slot 0 is already selected; nothing to rescue.")
        return True
    report(
        f"Verify: loader {BL_SIZE} B at 0x0, stock slot 0 {MAX_IMAGE - BL_SIZE} B at {BL_SIZE:#x}"
    )
    report(f"Then write: factory boot selection {OTA_SIZE} B at {OTA_ADDR:#x} from the backup")
    report("Nothing else is written; slot 1 and the private store stay as they are.")
    if not confirm("rescue-selector"):
        return False
    _verify_fallback(device, stock, report)
    _fresh_contact(device, selector)
    state["selector"] = "writing-factory"
    _save_state(folder, state)
    _replace_sector(device, OTA_ADDR, stock[OTA_ADDR:SLOT1_APP])
    state["selector"] = "factory"
    _save_state(folder, state)
    report("Factory boot selection written and read back. Cold boot and confirm stock starts.")
    return True


def restore(
    device: XR872Flasher,
    folder: Path,
    stock: bytes,
    *,
    confirm: Confirm,
    report: Report = print,
    image: bytes | None = None,
    budget: float = DEFAULT_BUDGET,
    clock: Callable[[], float] = time.monotonic,
) -> bool:
    """Erase what this installer recorded writing; returns True once clean."""
    state = load_state(folder, stock)
    _require_bootstrap(state)
    selector = _identify(device, stock, report)
    _require_slot0(selector_kind(selector, stock))
    st = state["stage"]
    plan: list[int] = []
    if st is not None:
        chain = _chain(_staged_image(folder, st, image))
        if any(type(i) is not int or not 0 <= i < len(chain) // SEC for i in st["touched"]):
            raise ValueError("Journal contains an invalid slot 1 sector; not erasing anything")
        unrelated = []
        # The header goes first, so a half-erased candidate is never loadable.
        for index in sorted(st["touched"]):
            address = SLOT1_APP + index * SEC
            current = _read(device, address, SEC)
            if current == BLANK:
                continue
            if not _consistent(current, chain[index * SEC : (index + 1) * SEC]):
                unrelated.append(address)
            plan.append(address)
        if unrelated:
            listed = ", ".join(f"{a:#x}" for a in unrelated[:4])
            raise ValueError(
                f"Slot 1 sector(s) {listed} no longer hold what this host wrote; not erasing anything"
            )
    store = _read(device, STORE, STORE_END - STORE)
    in_store = [STORE + i for i in range(0, len(store), SEC) if store[i : i + SEC] != BLANK]
    if in_store and not state["production"]:
        report(
            f"Private store at {STORE:#x}: {len(in_store)} sector(s) in use but no production image "
            "was activated from this journal; left as is"
        )
        in_store = []
    if st and st.get("guarded") and any(a >= STORE + 2 * SEC for a in in_store):
        raise ValueError(
            "Unexpected data outside the guarded settings sectors; not erasing anything"
        )
    plan += in_store
    runs: list[list[int]] = []
    for address in plan:
        if runs and runs[-1][1] == address:
            runs[-1][1] += SEC
        else:
            runs.append([address, address + SEC])
    for lo, hi in runs:
        what = "staged candidate" if lo < SYSINFO_ADDR else "production config/state"
        report(f"Erase and verify {hi - lo} B at {lo:#x} ({what})")
    if not plan:
        if st is not None or state["production"]:
            _finish_restore(folder, state)
        report("Nothing recorded by this host is left in slot 1 or the private store.")
        return True
    if not confirm("restore"):
        return False
    _verify_fallback(device, stock, report)
    _fresh_contact(device, selector)
    start = clock()
    for n, address in enumerate(plan):
        if clock() - start > budget:
            report(
                f"Budget of {budget:.0f} s used: {n}/{len(plan)} sectors erased. Run restore again."
            )
            return False
        _erase(device, address)
        if st is not None and address < SYSINFO_ADDR:
            index = (address - SLOT1_APP) // SEC
            st["done"] = [i for i in st["done"] if i != index]
            _save_state(folder, state)
    _finish_restore(folder, state)
    report(f"{len(plan)} sector(s) erased and verified blank; loader and stock slot 0 verified.")
    return True


def _finish_restore(folder: Path, state: dict) -> None:
    state["stage"] = None
    state["production"] = False
    state.pop("promoted", None)
    state.pop("activated", None)
    state.pop("refresh", None)
    state.pop("guard_id", None)
    snapshots = state.pop("guarded_backup", None)
    state.pop("repair", None)
    state.pop("paired", None)
    _save_state(folder, state)
    (folder / STAGED_NAME).unlink(missing_ok=True)
    if snapshots:
        _discard_snapshots(folder)


# ── Entering BROM ────────────────────────────────────────────────────────────


def _close(ser) -> None:
    try:
        ser.close()
    except OSError:
        pass


def catch_rescue(
    open_port: Callable[[], Serial],
    *,
    timeout: float = 120.0,
    report: Report = print,
    clock: Callable[[], float] = time.monotonic,
    sleep: Callable[[float], None] = time.sleep,
) -> XR872Flasher:
    """Catch a Hokku image's early rescue hatch and land in a verified BROM.

    Keeps (re)opening the port across USB re-enumeration, streams the rescue
    request until the image acknowledges it, then requires a BROM handshake
    and the F13 flash part. Nothing but the request and the BROM sync is sent."""
    deadline = clock() + timeout
    ser = None
    acked = banner = lost = False
    rx = bytearray()
    report(f"Rescue catch, up to {timeout:.0f} s: cold boot the frame now (power button or replug)")
    try:
        while clock() < deadline:
            if ser is None:
                try:
                    ser = open_port()
                except OSError:
                    sleep(0.05)
                    continue
                report(
                    "Port open: " + ("waiting for BROM" if acked else "sending the rescue request")
                )
                rx.clear()
            try:
                if not acked:
                    ser.write(RESCUE_MAGIC)
                    ser.timeout = 0.01
                    rx += ser.read(64)
                    if not banner and RESCUE_BANNER in rx:
                        banner = True
                        report("Rescue hatch window seen")
                    if RESCUE_ACK in rx:
                        acked = True
                        report("Rescue request acknowledged; the frame is restarting into BROM")
                        sleep(0.2)
                    del rx[:-64]
                    continue
                device = XR872Flasher(ser=ser)
                if device.sync(attempts=4, timeout_per=0.2):
                    check_device(device)
                    report("BROM handshake OK; F13 flash part verified")
                    ser = None
                    return device
            except OSError:
                if not lost:
                    report("Port lost; waiting for it to return")
                lost = True
                _close(ser)
                ser = None
    finally:
        if ser is not None:
            _close(ser)
    if acked:
        raise OSError("The rescue request was acknowledged but BROM never answered")
    raise OSError("No rescue acknowledgement: the Hokku image did not open its hatch")


class PortAbsent(OSError):
    """The explicit USB device was absent from a successful port enumeration."""


def catch_brom(
    open_port: Callable[[], Serial],
    *,
    timeout: float = 120.0,
    report: Report = print,
    clock: Callable[[], float] = time.monotonic,
    sleep: Callable[[float], None] = time.sleep,
) -> tuple[XR872Flasher, bool]:
    """Mask-ROM catch, independent of any application image.

    A replug alone does not prove a fresh boot: a battery-powered frame can
    already be in BROM and stay there. Require a positive stock reply on this
    same connection before a disconnect can count towards recovery."""
    deadline = clock() + timeout
    ser = open_port()
    try:
        identity = identify_stock(ser)
    except OSError:
        _close(ser)
        raise
    if identity is not None and identity.model_id != MODEL_BIGME_F13:
        _close(ser)
        raise ValueError("Not a stock F13")
    if identity is None:
        report("No initial stock reply; emergency entry only, not proof of recovery")
    gone = False
    report(f"Mask-ROM catch, up to {timeout:.0f} s: unplug USB, replug it, then short-press power")
    try:
        while clock() < deadline:
            if ser is None:
                try:
                    ser = open_port()
                except PortAbsent:
                    gone = True
                    sleep(0.02)
                    continue
                except OSError:
                    sleep(0.02)
                    continue
            try:
                if hammer_sync(ser, duration=0.5):
                    device = XR872Flasher(ser=ser)
                    if device.sync(attempts=30, timeout_per=0.1):
                        check_device(device)
                        report("BROM handshake OK; F13 flash part verified")
                        ser = None
                        proven = gone and identity is not None
                        if proven:
                            _caught.add(device)
                        return device, proven
            except OSError:
                _close(ser)
                ser = None
    finally:
        if ser is not None:
            _close(ser)
    raise OSError("No mask-ROM catch: unplug, replug, then short-press within the window")


def enter_from_hokku(
    ser, *, report: Report = print, sleep: Callable[[float], None] = time.sleep
) -> XR872Flasher:
    """From a running Hokku F13 image: identify it by `status`, then `upgrade`."""
    ser.reset_input_buffer()
    ser.write(b"\nstatus\n")
    ser.flush()
    rx = bytearray()
    for _ in range(40):
        ser.timeout = 0.05
        rx += ser.read(256)
        if b"confirm=" in rx:
            break
    match = re.search(
        rb"status: fw=(\S+) model=\S+ image=HOKKU_TARGET:bigme_f13; HOKKU_TRIAL:([01]);\r?\n",
        rx,
    )
    if match is None:
        raise ValueError("No Hokku F13 status reply; not sending upgrade")
    mode = "production"
    if match.group(2) == b"1":
        mode = "guarded" if GUARDED in rx else "trial"
    elif re.findall(rb"(?m)^status: upgrade=([^\r\n]*)\r?\n", rx[match.end() :]) != [b"ready"]:
        raise ValueError("No explicit production upgrade readiness; not sending upgrade")
    report(f"Hokku F13 {match.group(1).decode('ascii', 'replace')} ({mode})")
    ser.write(b"upgrade\n")
    ser.flush()
    sleep(0.55)
    device = XR872Flasher(ser=ser)
    if not device.sync(attempts=8, timeout_per=0.18):
        raise OSError("No BROM handshake after upgrade")
    check_device(device)
    return device
