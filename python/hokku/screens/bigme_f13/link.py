"""Qualify a stock F13's fast USB path without touching its flash.

A link qualification is not proof of independent recovery. Both are needed.
The deadlines include identity, reads, operator prompts and journal syncs.
"""

from __future__ import annotations

import hashlib
import platform
import time
from pathlib import Path

from hokku.common.xr872.flasher import FAST_BAUD, XR872Flasher
from hokku.screens.bigme_f13 import bootstrap as b

# USB has disappeared after ~298 s. This is an upper limit, not a promise
# the device will stay up that long. Reserve a whole erase/write/readback.
SESSION_SECONDS = 240
SECTOR_RESERVE = 20
MAX_AGE = 24 * 3600


def _path_id(port: str) -> str:
    return hashlib.sha256(f"{platform.node()}\0{port}\0{FAST_BAUD}".encode()).hexdigest()


def _current(state: dict, port: str) -> dict:
    proof = state.get("fast_link", {})
    if proof.get("path") == _path_id(port) and 0 <= time.time() - proof["start"] < MAX_AGE:
        return proof
    return {}


def require_qualified(state: dict, port: str) -> None:
    if _current(state, port).get("sessions") != 2:
        raise ValueError(
            "Need two matching link-check --fast sessions on this port within 24 hours"
        )


def invalidate(folder: Path, stock: bytes) -> None:
    state = b.load_state(folder, stock)
    if state.pop("fast_link", None) is not None:
        b._save_state(folder, state)


def check_protected(device: XR872Flasher, stock: bytes) -> None:
    # The transition checks the loader, both app windows, selector, identity
    # and private records. Match the gaps, vendor picture banks and tail too.
    backup = memoryview(stock)
    for lo, hi in (
        (b.MAX_IMAGE, b.OTA_ADDR),
        (b.SLOT1_APP + b.MAX_IMAGE - b.BL_SIZE, b.SYSINFO_ADDR),
        (b.SYSINFO_ADDR + b.SEC, b.STORE),
        (b.STORE_END, b.FLASH_BYTES),
    ):
        for addr in range(lo, hi, b.READ_BLOCK):
            n = min(b.READ_BLOCK, hi - addr)
            if b._read(device, addr, n) != backup[addr : addr + n]:
                raise ValueError(
                    f"Protected data differs in block at {addr:#x}; stop and investigate"
                )


def _pass(device: XR872Flasher, stock: bytes) -> str:
    digest = hashlib.sha256()
    backup = memoryview(stock)
    # Ranges with known owners. Read in order, once each. Selector, slot 1
    # and settings can legitimately differ from the original factory dump.
    for lo, hi, original in (
        (0, b.OTA_ADDR, True),
        (b.OTA_ADDR, b.SLOT1_APP, False),
        (b.SLOT1_APP, b.SLOT1_APP + b.MAX_IMAGE - b.BL_SIZE, False),
        (b.SLOT1_APP + b.MAX_IMAGE - b.BL_SIZE, b.STORE, True),
        (b.STORE, b.STORE_END, False),
        (b.STORE_END, b.FLASH_BYTES, True),
    ):
        for addr in range(lo, hi, b.READ_BLOCK):
            n = min(b.READ_BLOCK, hi - addr)
            data = b._read(device, addr, n)
            if original and data != backup[addr : addr + n]:
                raise ValueError(f"Factory data differs at block {addr:#x}; no qualification")
            if addr == b.OTA_ADDR and b._selector(data) != 0:
                raise ValueError("Link check requires the verified factory selection")
            digest.update(data)
    return digest.hexdigest()


def qualify(device: XR872Flasher, folder: Path, stock: bytes, port: str) -> None:
    # Called only after a fresh stock identity, upgrade and high-baud sync.
    state = b.load_state(folder, stock)
    previous = _current(state, port)
    invalidate(folder, stock)
    if device.ser.baudrate != FAST_BAUD:
        raise ValueError("Not at 921600 baud")
    start = time.time()
    first = _pass(device, stock)
    print("First full read complete; comparing a second full read")
    if _pass(device, stock) != first or (previous and previous["digest"] != first):
        raise ValueError("Full flash reads differ; discarded link evidence")
    b.check_device(device)
    device.require_time()
    count = 2 if previous else 1
    state["fast_link"] = {
        "path": _path_id(port),
        "start": previous.get("start", start),
        "digest": first,
        "sessions": count,
    }
    b._save_state(folder, state)
    print(
        f"Verified two matching 8 MiB reads at {FAST_BAUD} baud: session {count}/2. No writes to flash."
    )


def reserve_transition(device: XR872Flasher, steps: int, budget: float) -> None:
    # At 921600: ~0.27 s of payload plus nine 50 ms ROM command delays
    # per changed block. Allow 0.9 s per step plus one transaction in reserve.
    estimate = steps * 0.9
    if estimate > budget:
        raise ValueError("Insufficient time left for this transition; use a fresh session")
    device.require_time(estimate + SECTOR_RESERVE)
