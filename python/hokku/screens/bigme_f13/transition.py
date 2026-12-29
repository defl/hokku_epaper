"""Explicit F13 transitions between known images. Never write the active slot.

Unlike bootstrap.stage these operations replace occupied sectors. Authorise
only the exact predecessor, successor and the possible interrupted sector.
Never derive a write address from a journal, image header or device reply.
"""

from __future__ import annotations

import hashlib
import struct
import time
from pathlib import Path

from hokku.common.xr872.flasher import ERASE_TYPE_4K, XR872Flasher
from hokku.common.xr872.slots import SLOT_APP
from hokku.screens.bigme_f13 import bootstrap as b

APP_SIZE = b.MAX_IMAGE - b.BL_SIZE
PRIOR = "f13-prior.img"
REPAIR_SNAPSHOT = "f13-inactive.bin"


def _write_sector(device: XR872Flasher, addr: int, data: bytes, *, base: int) -> None:
    if (
        base not in (b.BL_SIZE, b.SLOT1_APP)
        or not base <= addr < base + APP_SIZE
        or addr % b.SEC
        or len(data) != b.SEC
    ):
        raise ValueError("Outside the inactive application area")
    if b._read(device, addr, b.SEC) != b.BLANK:
        if not device.erase_flash(addr, ERASE_TYPE_4K):
            raise OSError(b.LOST.format(addr))
        if b._read(device, addr, b.SEC) != b.BLANK:
            raise ValueError(f"Erase failed at {addr:#x}")
    for lo, hi in ((512, b.SEC), (0, 512)):
        part = data[lo:hi]
        if part == b.BLANK[lo:hi]:
            continue
        if addr == base and lo == 0 and b._read(device, addr, b.SEC)[512:] != data[512:]:
            raise ValueError("Body not verified; withheld application header")
        if not device.write_sector(addr + lo, part):
            raise OSError(b.LOST.format(addr + lo))
    if b._read(device, addr, b.SEC) != data:
        raise ValueError(f"Readback mismatch at {addr:#x}")


def _prior(folder: Path, stage: dict) -> bytes:
    # Recovery from a crash between replacing the artifact and saving the journal.
    for path in (folder / b.STAGED_NAME, folder / PRIOR):
        if path.exists():
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() == stage["image"]:
                return data
    raise ValueError("Missing exact predecessor image from this installation")


def _confirmation(device: XR872Flasher) -> tuple[int, int]:
    record = b._runtime_record(b._read(device, b.STORE + b.SEC, 2 * b.SEC))
    pending, confirmed = record[52] - 1, record[53] - 1
    if confirmed not in SLOT_APP or pending == confirmed:
        raise ValueError("Missing verified production confirmation or confirmed image is pending")
    return confirmed, pending


def _check_slot_one(
    device: XR872Flasher, state: dict, digest: str, candidate: bytes, report: b.Report
) -> None:
    """For stock return only, slot 1 may be the previously tested fallback."""
    confirmed, pending = _confirmation(device)
    if confirmed == 1:
        return
    if state["stage"]["image"] != digest:
        raise ValueError("Slot 1 is not a tested fallback; repair-slot from confirmed slot 0 first")
    if pending == 1:
        # A rollback leaves the failed peer marked pending. Only a completed
        # repair with a live byte-for-byte clone can supersede that marker.
        if state.get("repair") != {"source": 0, "digest": digest}:
            raise ValueError("Slot 1 is pending; repair-slot from confirmed slot 0 first")
        tx = state.get("transition")
        if not tx or tx["op"] != "restore-factory":
            b._compare(device, b.BL_SIZE, candidate, "Confirmed source of repair", report)


def select_slot(
    device: XR872Flasher,
    folder: Path,
    stock: bytes,
    image: bytes,
    sha256: str,
    *,
    slot: int,
    confirm: b.Confirm,
    recovery: str,
    dry_run: bool = False,
    report: b.Report = print,
) -> bool:
    """Recover a paired selector, never pointing at an interrupted write target."""
    b.validate_image(image)
    digest = b.require_artifact(image, sha256)
    state = b.load_state(folder, stock)
    stage = state["stage"]
    if (
        slot not in SLOT_APP
        or not state.get("paired")
        or not state["production"]
        or not stage
        or stage["trial"]
        or len(stage["done"]) != stage["sectors"]
        or b.load_backup(folder) != stock
    ):
        raise ValueError("Not a completed A/B installation")
    tx = state.get("transition")
    if tx and (
        tx["op"] not in ("repair-slot", "restore-factory")
        or tx.get("source", 1) != slot
        or tx["digest"] != digest
    ):
        raise ValueError("Only the pinned source of an interrupted transition can be selected")
    current = b._identify_session(device, stock, state, report)
    candidate = b._chain(image).ljust(APP_SIZE, b"\xff")
    b._compare(device, SLOT_APP[slot], candidate, f"Recovery slot {slot}", report)
    if slot == 1:
        _check_slot_one(device, state, digest, candidate, report)
    elif _confirmation(device)[0] != slot:
        raise ValueError("Slot 0 is not confirmed")
    if b.selector_kind(current, stock) in (("slot0", "factory") if not slot else ("slot1",)):
        return True
    report(f"Select pinned production slot {slot}; changes only the 4 KiB boot journal.")
    if dry_run:
        report("Dry run: no writes made.")
        return False
    if not confirm(b.recovery_proof(state, recovery)) or not confirm(f"select-tested-slot{slot}"):
        return False
    b._fresh_contact(device, current)
    state["selector"] = f"writing-slot{slot}"
    b._save_state(folder, state)
    b._replace_sector(device, b.OTA_ADDR, b.build_fdcm(slot).ljust(b.OTA_SIZE, b"\xff"))
    state["selector"] = f"slot{slot}"
    b._save_state(folder, state)
    return True


def _read_slot(device: XR872Flasher, base: int) -> bytes:
    return b"".join(
        b._read(device, base + off, min(b.READ_BLOCK, APP_SIZE - off))
        for off in range(0, APP_SIZE, b.READ_BLOCK)
    )


def replace_inactive(
    device: XR872Flasher,
    folder: Path,
    stock: bytes,
    image: bytes,
    sha256: str,
    *,
    operation: str,
    confirm: b.Confirm,
    recovery: str,
    dry_run: bool = False,
    report: b.Report = print,
    budget: float = b.DEFAULT_BUDGET,
    clock=time.monotonic,
) -> bool:
    """Replace only a verified selector's inactive app, header last.

    After pairing, repair may replace arbitrary bytes in the peer app window.
    Its snapshot authorizes exact sector progress, never a boot or a rollback.
    """
    if operation not in ("promote", "pair-slots", "repair-slot", "restore-factory"):
        raise ValueError("Unknown transition")
    digest = b.require_artifact(image, sha256)
    b.validate_image(image)
    if b.load_backup(folder) != stock:
        raise ValueError("Backup mismatch")
    state = b.load_state(folder, stock)
    stage = state["stage"]
    if not stage or not state["production"] or len(stage["done"]) != stage["sectors"]:
        raise ValueError("Missing complete persistent installation journal")
    proof = None if dry_run else b.recovery_proof(state, recovery)
    predecessor = previous = b""
    original = stock[b.BL_SIZE : b.MAX_IMAGE]
    candidate = b._chain(image).ljust(APP_SIZE, b"\xff")
    tx = state.get("transition")
    if tx and (tx["op"] != operation or tx["digest"] != digest):
        raise ValueError("Finish the recorded transition with its pinned artifact first")
    selector = b._identify_owner(device, stock, report)
    active = b._selector(selector)
    base = SLOT_APP[1 - active]
    guard_id = None
    if operation == "promote":
        if not stage.get("guarded") or state.get("paired") or active != 0:
            raise ValueError("Promotion requires the recorded guarded build and stock selected")
        predecessor = _prior(folder, stage)
        if b._image_mode(predecessor) != "guarded":
            raise ValueError("Not the known guarded predecessor")
        before = b._chain(predecessor).ljust(APP_SIZE, b"\xff")
        after = candidate
        b._compare(device, b.BL_SIZE, original, "Selected stock fallback", report)
        guard_id = b.check_guarded_store(device)
    else:
        if stage["trial"]:
            raise ValueError("A/B requires a production image")
        if operation != "repair-slot" and active != 1:
            raise ValueError("Requires VERIFIED slot 1; refusing to replace the selected slot")
        if tx and tx.get("source", 1) != active:
            raise ValueError("Selected slot changed since the recorded transition")
        b._compare(device, SLOT_APP[active], candidate, "Selected fallback", report)
        if operation == "pair-slots":
            if state.get("paired") or stage["image"] != digest or state["selector"] != "slot1":
                raise ValueError(
                    "Only the confirmed, journalled slot 1 image may replace the factory app"
                )
            if _confirmation(device) != (1, -1):
                raise ValueError("Missing verified confirmation of production slot 1")
            before, after = original, candidate
        elif not state.get("paired"):
            raise ValueError("No completed A/B conversion in this journal")
        elif operation == "repair-slot":
            if _confirmation(device)[0] != active:
                raise ValueError(
                    "Selected source is not confirmed; reselect the confirmed slot first"
                )
            if tx:
                before = (folder / REPAIR_SNAPSHOT).read_bytes()
                b.require_artifact(before, tx["prior"])
                if len(before) != APP_SIZE:
                    raise ValueError("Invalid inactive application snapshot")
            else:
                before = _read_slot(device, base)
            after = candidate
        else:
            _check_slot_one(device, state, digest, candidate, report)
            if tx:
                previous = (folder / PRIOR).read_bytes()
                b.require_artifact(previous, tx["prior"])
            else:
                previous = _read_production(device, stock, base)
            b.validate_image(previous)
            before, after = b._chain(previous).ljust(APP_SIZE, b"\xff"), original
    progress = tx or {
        "op": operation,
        "digest": digest,
        "source": active,
        "next": 0,
        "pending": False,
    }
    changed = [
        i for i in range(b.SEC, APP_SIZE, b.SEC) if before[i : i + b.SEC] != after[i : i + b.SEC]
    ]
    # Invalidate the entire first sector before any other erase. Restore it last,
    # even if its header bytes happen to be identical across revisions.
    steps = [] if operation == "repair-slot" and before == after else [0, *changed, 0]
    index = progress["next"]
    if type(index) is not int or not 0 <= index <= len(steps):
        raise ValueError("Invalid sector progress in journal")
    expected = bytearray(before)
    for i, offset in enumerate(steps[:index]):
        expected[offset : offset + b.SEC] = b.BLANK if i == 0 else after[offset : offset + b.SEC]
    bad = (
        []
        if operation == "repair-slot" and not tx
        else b._scan(device, base, bytes(expected), "Inactive slot", report)
    )
    if bad:
        if not progress["pending"] or index == len(steps) or bad != [steps[index]]:
            raise ValueError(f"Unrecognised inactive data at {base + bad[0]:#x}; refusing write")
        off = bad[0]
        current = b._read(device, base + off, b.SEC)
        if not (
            b._consistent(current, bytes(expected[off : off + b.SEC]))
            or b._consistent(current, b.BLANK if not index else after[off : off + b.SEC])
        ):
            raise ValueError("Interrupted sector does not match either authorised image")
    report(
        f"{operation}: {max(0, len(steps) - 1)} sectors in {base:#x}..{base + APP_SIZE:#x} "
        f"(end exclusive); selector unchanged (slot {active}). SHA-256 {digest}"
    )
    b._fresh_contact(device, selector)
    if proof is None:
        report("Dry run: transition checks passed; no recovery proof recorded or writes made.")
        return False
    if not confirm(proof):
        return False
    if operation == "pair-slots" and not confirm("slot1-boot-and-recovery-tested"):
        return False
    if not confirm(
        {
            "pair-slots": "replace-factory-slot0",
            "promote": "replace-guarded-slot1",
            "repair-slot": f"replace-inactive-slot{1 - active}",
            "restore-factory": "reconstruct-factory-slot0",
        }[operation]
    ):
        return False
    if not tx:
        if operation == "promote":
            b._write_private(folder / PRIOR, predecessor)
        elif operation == "repair-slot":
            b._write_private(folder / REPAIR_SNAPSHOT, before)
            progress["prior"] = hashlib.sha256(before).hexdigest()
        elif operation == "restore-factory":
            b._write_private(folder / PRIOR, previous)
            progress["prior"] = hashlib.sha256(previous).hexdigest()
        state["transition"] = progress
    start = clock()
    for i in range(index, len(steps)):
        if clock() - start >= budget:
            report("Time budget used; resume with the same operation and artifact")
            return False
        off = steps[i]
        addr = base + off
        old = bytes(expected[off : off + b.SEC])
        want = b.BLANK if i == 0 else after[off : off + b.SEC]
        current = b._read(device, addr, b.SEC)
        if current != old and not (
            i == index
            and progress["pending"]
            and (b._consistent(current, old) or b._consistent(current, want))
        ):
            raise ValueError(f"Inactive sector changed at {addr:#x}")
        b._fresh_contact(device, selector)
        progress.update(next=i, pending=True)
        b._save_state(folder, state)
        if current != want:
            _write_sector(device, addr, want, base=base)
        expected[off : off + b.SEC] = want
        progress.update(next=i + 1, pending=False)
        b._save_state(folder, state)
    b._fresh_contact(device, selector)
    if operation != "pair-slots":
        b._write_private(folder / b.STAGED_NAME, image)
        n = len(b._chain(image)) // b.SEC
        state["stage"] = {
            "image": digest,
            "trial": False,
            "sectors": n,
            "touched": [i for i in range(n) if candidate[i * b.SEC : (i + 1) * b.SEC] != b.BLANK],
            "done": list(range(n)),
        }
    state["selector"] = f"slot{active}"
    if operation == "promote":
        state["promoted"] = True
        state["guard_id"] = guard_id
    elif operation == "repair-slot":
        state["repair"] = {"source": active, "digest": digest}
    else:
        state["paired"] = operation == "pair-slots"
        state.pop("repair", None)
    state.pop("transition")
    b._save_state(folder, state)
    if operation == "repair-slot":
        (folder / REPAIR_SNAPSHOT).unlink(missing_ok=True)
    report("Complete. All changed sectors verified; selector unchanged.")
    return True


def _read_production(device: XR872Flasher, stock: bytes, base: int) -> bytes:
    """Reconstitute a canonical OTA image using only the supplied factory loader."""
    data = stock[: b.BL_SIZE] + _read_slot(device, base)
    offset = b.BL_SIZE
    for _ in range(2 + len(b.WLAN)):
        if not b.BL_SIZE <= offset <= b.MAX_IMAGE - 64:
            raise ValueError("Not an F13 production chain")
        size, nxt = struct.unpack_from("<I16xI", data, offset + 12)
        if nxt == b.END:
            image = bytes(data[: offset + 64 + size])
            b.validate_image(image)
            return image
        offset = nxt
    raise ValueError("Missing F13 end of chain")
