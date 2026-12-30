"""Explicit F13 transitions between known images. Never write the active slot.

Unlike bootstrap.stage these operations replace occupied sectors. Authorise
only the exact predecessor, successor and the possible interrupted sector.
Never derive a write address from a journal, image header or device reply.
"""

from __future__ import annotations

import hashlib
import struct
import time
from collections.abc import Callable
from pathlib import Path

from hokku.common.xr872.flasher import ERASE_TYPE_4K, XR872Flasher
from hokku.common.xr872.slots import SLOT_APP
from hokku.screens.bigme_f13 import bootstrap as b

APP_SIZE = b.MAX_IMAGE - b.BL_SIZE
PRIOR = "f13-prior.img"
REPAIR_SNAPSHOT = "f13-inactive.bin"


def _write_sector(
    device: XR872Flasher, addr: int, data: bytes, current: bytes, *, base: int
) -> None:
    if (
        base not in (b.BL_SIZE, b.SLOT1_APP)
        or not base <= addr < base + APP_SIZE
        or addr % b.SEC
        or len(data) != b.SEC
    ):
        raise ValueError("Outside the inactive application area")
    if current != b.BLANK:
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


def _save_snapshot(path: Path, data: bytes) -> None:
    # A crash may have left a snapshot before the journal rename. Only
    # reuse the identical file; never clobber a different owner's backup.
    if path.is_symlink() or (path.exists() and path.read_bytes() != data):
        raise ValueError(f"Unexpected existing {path.name}; preserve it before continuing")
    b._write_private(path, data)


def _steps(before: bytes, after: bytes) -> list[int]:
    """Invalidate the header first. Only demote includes the private store,
    immediately after the app in memory, never contiguous on the device."""
    if len(before) != len(after) or len(before) not in (APP_SIZE, APP_SIZE + b.STORE_END - b.STORE):
        raise ValueError("Wrong inactive image or snapshot size")
    if before == after:
        return []
    offsets = [
        *range(b.SEC, APP_SIZE, b.SEC),
        *range(len(before) - b.SEC, APP_SIZE - b.SEC, -b.SEC),
    ]
    changed = [i for i in offsets if before[i : i + b.SEC] != after[i : i + b.SEC]]
    return [0, *changed, 0]


def _check_progress(
    progress: dict, steps: list[int], before: bytes, after: bytes, live: bytes
) -> None:
    """Only the one journalled in-flight sector may be partially erased/programmed."""
    index = progress["next"]
    if (
        type(index) is not int
        or not 0 <= index <= len(steps)
        or type(progress["pending"]) is not bool
        or (progress["pending"] and index == len(steps))
        or len(live) != len(before)
    ):
        raise ValueError("Invalid sector progress in journal")
    expected = bytearray(before)
    for i, off in enumerate(steps[:index]):
        expected[off : off + b.SEC] = b.BLANK if not i else after[off : off + b.SEC]
    if progress["pending"]:
        off = steps[index]
        old = bytes(expected[off : off + b.SEC])
        want = b.BLANK if not index else after[off : off + b.SEC]
        current = live[off : off + b.SEC]
        if not (b._consistent(current, old) or b._consistent(current, want)):
            raise ValueError("Interrupted sector does not match either authorised image")
        expected[off : off + b.SEC] = current
    if expected != live:
        raise ValueError("Unrecognised inactive data outside the pending sector; refusing write")


def _apply_steps(
    device: XR872Flasher,
    folder: Path,
    state: dict,
    selector: bytes,
    base: int,
    steps: list[int],
    live: bytes,
    after: bytes,
    report: b.Report,
    deadline: float,
    clock: Callable[[], float],
) -> bool:
    progress = state["transition"]
    start = progress["next"]
    for i in range(start, len(steps)):
        if clock() >= deadline:
            report("Time budget used; resume with the same operation and artifact")
            return False
        off = steps[i]
        private = off >= APP_SIZE
        if private and (progress["op"] != "demote" or base != b.SLOT1_APP):
            raise ValueError("Only guarded return may write the private store")
        addr = b.STORE + off - APP_SIZE if private else base + off
        want = b.BLANK if not i else after[off : off + b.SEC]
        # The header is the sole sector visited twice in one session.
        old = b.BLANK if off == 0 and i and not start else live[off : off + b.SEC]
        b._fresh_contact(device, selector)
        if b._read(device, addr, b.SEC) != old:
            raise ValueError(f"Inactive sector changed at {addr:#x}")
        progress.update(next=i, pending=True)
        b._save_state(folder, state)
        if old != want:
            if private:
                b._replace_sector(device, addr, want, old)
            else:
                _write_sector(device, addr, want, old, base=base)
        progress.update(next=i + 1, pending=False)
        b._save_state(folder, state)
    b._fresh_contact(device, selector)
    return True


def _complete_stage(folder: Path, image: bytes, digest: str, *, guarded: bool = False) -> dict:
    b._write_private(folder / b.STAGED_NAME, image)
    chain = b._chain(image)
    n = len(chain) // b.SEC
    stage = {
        "image": digest,
        "trial": guarded,
        "sectors": n,
        "touched": [i for i in range(n) if chain[i * b.SEC : (i + 1) * b.SEC] != b.BLANK],
        "done": list(range(n)),
    }
    if guarded:
        stage["guarded"] = True
    return stage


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
    reserve: Callable[[int], None] | None = None,
) -> bool:
    """Replace only a verified selector's inactive app, header last.

    After pairing, repair may replace arbitrary bytes in the peer app window.
    Its snapshot authorizes exact sector progress, never a boot or a rollback.
    """
    deadline = clock() + budget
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
    predecessor = previous = store = b""
    original = stock[b.BL_SIZE : b.MAX_IMAGE]
    candidate = b._chain(image).ljust(APP_SIZE, b"\xff")
    tx = state.get("transition")
    if tx and (tx["op"] != operation or tx["digest"] != digest):
        raise ValueError("Finish the recorded transition with its pinned artifact first")
    selector = b._identify_owner(device, stock, report)
    active = b._selector(selector)
    base = SLOT_APP[1 - active]
    if operation == "promote":
        if active != 0 or (tx and tx.get("source") != 0):
            raise ValueError("Promotion requires stock selected")
        predecessor = (folder / (b.GUARDED_IMAGE if tx else b.STAGED_NAME)).read_bytes()
        b._guarded_installation(state, predecessor)
        if b._image_mode(predecessor) != "guarded":
            raise ValueError("Not the known guarded predecessor")
        before = b._chain(predecessor).ljust(APP_SIZE, b"\xff")
        after = candidate
        b._compare(device, b.BL_SIZE, original, "Selected stock fallback", report)
        store = b._read(device, b.STORE, b.STORE_END - b.STORE)
        b._validate_guarded_store(store)
        if tx:
            if store != b._guarded_snapshot(folder, state):
                raise ValueError("Guarded settings changed during promotion")
            backup = state["guarded_backup"]
            if backup["image"] != stage["image"] or backup["production"] != digest:
                raise ValueError("Mismatched guarded promotion snapshot")
            b.require_artifact((folder / b.PRODUCTION_IMAGE).read_bytes(), digest)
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
    steps = _steps(before, after)
    live = before if operation == "repair-slot" and not tx else _read_slot(device, base)
    _check_progress(progress, steps, before, after, live)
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
    if reserve:
        reserve(len(steps) - progress["next"])
    if clock() >= deadline:
        report("Time budget used; start a new session")
        return False
    if operation == "promote":
        b._recheck_owner(device, stock, selector, report)
        if b._read(device, b.STORE, len(store)) != store:
            raise ValueError("Guarded settings changed before promotion")
    if not tx:
        if operation == "promote":
            _save_snapshot(folder / b.GUARDED_IMAGE, predecessor)
            _save_snapshot(folder / b.GUARDED_STORE, store)
            _save_snapshot(folder / b.PRODUCTION_IMAGE, image)
            state["guard_id"] = b._guard_id(store)
            state["guarded_backup"] = {
                "image": stage["image"],
                "store": hashlib.sha256(store).hexdigest(),
                "production": digest,
            }
        elif operation == "repair-slot":
            b._write_private(folder / REPAIR_SNAPSHOT, before)
            progress["prior"] = hashlib.sha256(before).hexdigest()
        elif operation == "restore-factory":
            b._write_private(folder / PRIOR, previous)
            progress["prior"] = hashlib.sha256(previous).hexdigest()
        state["transition"] = progress
        b._save_state(folder, state)
    if not _apply_steps(
        device, folder, state, selector, base, steps, live, after, report, deadline, clock
    ):
        return False
    if operation != "pair-slots":
        state["stage"] = _complete_stage(folder, image, digest)
    state["selector"] = f"slot{active}"
    discard = False
    if operation == "promote":
        state["promoted"] = True
    elif operation == "pair-slots":
        state["paired"] = True
        discard = bool(state.pop("guarded_backup", None))
        state.pop("repair", None)
    elif operation == "repair-slot":
        state["repair"] = {"source": active, "digest": digest}
    else:
        state["paired"] = False
        state.pop("repair", None)
    state.pop("transition")
    b._save_state(folder, state)
    if discard:
        b._discard_snapshots(folder)
    if operation == "repair-slot":
        (folder / REPAIR_SNAPSHOT).unlink(missing_ok=True)
    report("Complete. All changed sectors verified; selector unchanged.")
    return True


def demote(
    device: XR872Flasher,
    folder: Path,
    stock: bytes,
    image: bytes,
    sha256: str,
    *,
    confirm: b.Confirm,
    recovery: str,
    dry_run: bool = False,
    report: b.Report = print,
    budget: float = b.DEFAULT_BUDGET,
    clock=time.monotonic,
    reserve: Callable[[int], None] | None = None,
) -> bool:
    """Undo this journal's guarded promotion, never an A/B installation or re-provision."""
    deadline = clock() + budget
    digest = b.require_artifact(image, sha256)
    if b._image_mode(image) != "guarded" or b.load_backup(folder) != stock:
        raise ValueError("Expected the exact guarded artifact and factory backups")
    state = b.load_state(folder, stock)
    tx = state.get("transition")
    backup = state.get("guarded_backup")
    stage = state["stage"]
    if (
        not backup
        or state.get("paired")
        or not state["production"]
        or not stage
        or backup["image"] != digest
        or (tx and (tx.get("source") != 0 or tx["op"] not in ("promote", "demote")))
    ):
        raise ValueError("No matching guarded promotion to reverse")
    proof = None if dry_run else b.recovery_proof(state, recovery)
    b.require_artifact((folder / b.GUARDED_IMAGE).read_bytes(), digest)
    original = b._guarded_snapshot(folder, state)
    promoted = (folder / b.PRODUCTION_IMAGE).read_bytes()
    prod_digest = b.require_artifact(promoted, backup["production"])
    b.validate_image(promoted)
    if state.get("promoted"):
        n = len(b._chain(promoted)) // b.SEC
        if (
            stage["trial"]
            or stage["image"] != prod_digest
            or stage["sectors"] != n
            or stage["done"] != list(range(n))
            or (tx and tx["op"] != "demote")
        ):
            raise ValueError("Missing completed promotion journal")
    else:
        b._guarded_installation(state, image)
        if not tx or (tx["op"] == "promote" and tx["digest"] != prod_digest):
            raise ValueError("Missing interrupted promotion journal")

    selector = b._identify_owner(device, stock, report)
    if b._selector(selector) != 0:
        raise ValueError("Guarded return requires verified stock slot 0 selected")
    b._compare(device, b.BL_SIZE, stock[b.BL_SIZE : b.MAX_IMAGE], "Selected stock fallback", report)
    app = _read_slot(device, b.SLOT1_APP)
    store = b._read(device, b.STORE, b.STORE_END - b.STORE)
    live = app + store
    guarded = b._chain(image).ljust(APP_SIZE, b"\xff")
    after = guarded + original
    if tx and tx["op"] == "demote":
        if tx["digest"] != digest:
            raise ValueError("Different guarded return in progress")
        before = (folder / b.DEMOTE_SOURCE).read_bytes()
        b.require_artifact(before, tx["prior"])
        progress = tx
    else:
        candidate = b._chain(promoted).ljust(APP_SIZE, b"\xff")
        if tx:
            _check_progress(tx, _steps(guarded, candidate), guarded, candidate, app)
        elif app != candidate:
            raise ValueError("Inactive slot is not the exact promoted image")
        if store != original:
            if not state.get("promoted") or state.get("activated") != prod_digest:
                raise ValueError("Guarded settings changed without production activation")
            b._check_production_store(store, state, original, reverting=True)
        before = live
        progress = {
            "op": "demote",
            "digest": digest,
            "source": 0,
            "prior": hashlib.sha256(before).hexdigest(),
            "next": 0,
            "pending": False,
        }
    steps = _steps(before, after)
    _check_progress(progress, steps, before, after, live)
    remaining = len(steps) - progress["next"]
    report(
        f"demote: {remaining} remaining steps in slot 1 and the private store; "
        f"stock stays selected. Guarded SHA-256 {digest}"
    )
    b._fresh_contact(device, selector)
    if proof is None:
        report("Dry run: guarded return checks passed; no writes made.")
        return False
    if not confirm(proof) or not confirm("restore-guarded-slot1-and-settings"):
        return False
    if reserve:
        reserve(remaining)
    if clock() >= deadline:
        report("Time budget used; start a new session")
        return False
    b._recheck_owner(device, stock, selector, report)
    if b._read(device, b.STORE, len(store)) != store:
        raise ValueError("Private settings changed before guarded return")
    if progress is not tx:
        # Preserve the exact mixed/torn preimage, not permission to accept
        # arbitrary combinations of old and new sectors on a later retry.
        _save_snapshot(folder / b.DEMOTE_SOURCE, before)
        state["transition"] = progress
        b._save_state(folder, state)
    if not _apply_steps(
        device, folder, state, selector, b.SLOT1_APP, steps, live, after, report, deadline, clock
    ):
        return False
    b._compare(device, b.STORE, original, "Guarded settings", report)
    state["stage"] = _complete_stage(folder, image, digest, guarded=True)
    state["activated"] = digest
    state["selector"] = "slot0"
    for key in ("transition", "promoted", "guarded_backup", "guard_id"):
        state.pop(key, None)
    b._save_state(folder, state)
    b._discard_snapshots(folder)
    (folder / b.DEMOTE_SOURCE).unlink(missing_ok=True)
    report("Guarded image and DAILY settings restored. Stock selected; activate separately.")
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
