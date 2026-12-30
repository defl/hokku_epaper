#!/usr/bin/env python3
"""Local Bigme F13 setup over USB. Every write is a dry run without --write; no F7 fallback."""

from __future__ import annotations

import argparse
import sys
import time
from collections.abc import Sequence
from pathlib import Path

from serial.tools import list_ports

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python"))

from hokku.common.xr872.catch import open_stable
from hokku.common.xr872.flasher import FAST_BAUD, XR872Flasher
from hokku.common.xr872.identity import MODEL_BIGME_F13, identify_stock
from hokku.screens.bigme_f13 import bootstrap, link, transition

CH340 = (0x1A86, 0x7523)
STOCK_TRANSITIONS = ("promote", "refresh-production", "demote")
TRANSITIONS = (
    "promote",
    "refresh-production",
    "adopt-ota",
    "pair-slots",
    "repair-slot",
    "restore-factory",
    "select-zero",
    "select-one",
)
WRITES = ("stage", "activate", "demote", "rescue-selector", "restore", *TRANSITIONS)

EPILOG = """\
Each step is its own BROM session and re-identifies the unit. Write steps list
every region first and are dry runs until --write.

  1. backup    --backup DIR --port P               two full reads; never overwrites DIR
  2. inspect   --backup DIR --image IMG --sha256 H  offline: backup pair, image, journal
  3. status    --backup DIR --port P --entry catch  unplug, replug, short-press power;
               twice, to record that this unit can be caught without any app image
  4. stage     --backup DIR --port P --image IMG --sha256 H --write
               slot 1 only, header sector last; repeat until "Staging complete"
  5. activate  --backup DIR --port P --image IMG --sha256 H --write
               re-verifies loader, stock slot 0 and slot 1, then selects slot 1
               (production and guarded images also need --production-from-stock)

  link-check --fast two complete reads, repeat from a second fresh stock boot
  promote           replace a journalled guarded image with production (stock selected)
  refresh-production replace confirmed production in slot 1 (stock selected); activate next
  demote            restore the prior guarded image and settings (stock selected)
  adopt-ota         record wireless A/B after OTA; pin selected confirmed build (host only)
  pair-slots        optionally clone confirmed slot 1 over the factory app via USB
  repair-slot       clone confirmed selected production into its paired peer, header last
  restore-factory   reconstruct the factory app with verified production slot 1 selected
  select-zero       recover a paired selector onto confirmed slot 0
  select-one        recover onto confirmed or tested slot 1 before restoring factory slot 0
  Transitions need --image and --sha256. Occupied-slot writes require recovery proof.
  promote, refresh-production, demote and persistent activation require fresh stock
  sessions, --fast and two link checks. adopt-ota --write changes only host files.
  Re-run the same command if a time budget stops the operation.

Recovery:
  --entry rescue    catch a Hokku image's early rescue hatch during a cold boot
  rescue-selector   write the backup's factory boot selection, from any state
  restore           after stock boots: erase only what this host recorded writing
"""

PROOF_TEXT = {
    "recovery-proven": (
        "The journal records BROM entries on this unit without the Hokku image. "
        "Continue only if you can repeat that now."
    ),
    "external-recovery-tested-twice": (
        "You attest that you physically demonstrated recovery TWICE on this exact unit "
        "without either application (stock or Hokku). Console upgrade, the rescue hatch, "
        "an existing BROM session, or a plan to use external hardware are not proof."
    ),
    "select-tested-slot1": "Proceed only with the exact tested production build or its verified clone.",
}


def _opener(port: str):
    def open_port():
        devices = [d for d in list_ports.comports() if d.device == port]
        if not devices:
            raise bootstrap.PortAbsent(f"{port} is not present")
        if len(devices) != 1 or (devices[0].vid, devices[0].pid) != CH340:
            raise ValueError("Choose the connected F13's CH340 port explicitly")
        ser = open_stable(port)
        ser.write_timeout = 2.0
        return ser

    return open_port


def connect(port: str, entry: str, timeout: float) -> tuple[XR872Flasher, bool]:
    """A verified BROM session and whether the port re-enumerated during a catch.

    Never sends a mode change to an unidentified frame."""
    open_port = _opener(port)
    if entry == "catch":
        return bootstrap.catch_brom(open_port, timeout=timeout)
    if entry == "rescue":
        return bootstrap.catch_rescue(open_port, timeout=timeout), False
    ser = open_port()
    try:
        if entry == "hokku":
            return bootstrap.enter_from_hokku(ser), False
        if entry == "stock":
            identity = identify_stock(ser)
            if (
                identity is None
                or identity.model_id != MODEL_BIGME_F13
                or identity.firmware_version != "2.2.8"
            ):
                raise ValueError("No supported F13 2.2.8 stock reply; try immediately after wake")
            print("Stock Bigme F13:", identity.firmware_version)
            ser.write(b"\r\n")
            ser.flush()
            time.sleep(0.08)
            ser.write(b"upgrade\n")
            ser.flush()
            time.sleep(0.55)
        f = XR872Flasher(ser=ser)
        if not f.sync(attempts=8, timeout_per=0.18):
            raise OSError("No BROM handshake. Remain on stock; do not try the F7 flasher.")
        bootstrap.check_device(f)
        return f, False
    except (OSError, ValueError):
        ser.close()
        raise


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, epilog=EPILOG, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "operation",
        choices=("backup", "inspect", "status", "link-check", *WRITES),
    )
    ap.add_argument(
        "--backup", type=Path, required=True, help="private directory: backup pair and journal"
    )
    ap.add_argument("--port", help="explicit USB serial device (not needed for inspect)")
    ap.add_argument(
        "--entry",
        choices=("stock", "brom", "catch", "rescue", "hokku"),
        default="stock",
        help="stock: identify, then `upgrade`; brom: already in BROM; catch: mask-ROM catch "
        "on replug (recorded as recovery proof); rescue: Hokku early hatch on cold boot; "
        "hokku: running Hokku image, `status` then `upgrade`",
    )
    ap.add_argument("--timeout", type=float, default=120.0, help="catch/rescue window, seconds")
    ap.add_argument(
        "--image", type=Path, help="F13 .img (stage/activate; optional inspect/restore)"
    )
    ap.add_argument("--sha256", help="full SHA-256 of the reviewed image; required with --image")
    ap.add_argument(
        "--budget",
        type=float,
        default=None,
        help="operation budget in seconds (default: 180 for promote/refresh-production/demote, "
        "otherwise 90); independent of the hard session cutoff",
    )
    ap.add_argument(
        "--recovery",
        choices=("catch", "external"),
        default="catch",
        help="proof of independent recovery: two recorded catches or two physical external tests",
    )
    ap.add_argument(
        "--production-from-stock",
        action="store_true",
        help="activate: allow a production or guarded image to be selected from stock",
    )
    ap.add_argument(
        "--write", action="store_true", help="enable interactive confirmation; otherwise dry-run"
    )
    ap.add_argument(
        "--fast",
        action="store_true",
        help="use 921600 baud after BROM identification; fail closed on loss of sync",
    )
    args = ap.parse_args(argv)
    op = args.operation
    if op == "link-check" and (not args.fast or args.entry != "stock"):
        ap.error("link-check requires --fast and a fresh --entry stock session")
    if args.budget is None:
        args.budget = 180 if op in STOCK_TRANSITIONS else bootstrap.DEFAULT_BUDGET
    if op in ("stage", "activate", "demote", *TRANSITIONS) and (
        args.image is None or not args.sha256
    ):
        ap.error("stage and activate need --image and --sha256; so do slot transitions")
    if args.image is not None and op not in (
        "inspect",
        "stage",
        "activate",
        "demote",
        "restore",
        *TRANSITIONS,
    ):
        ap.error("--image is only for inspect, stage, activate, restore and slot transitions")
    if op != "inspect" and not args.port:
        ap.error("Specify --port")
    if args.write and (op not in WRITES or not sys.stdin.isatty()):
        ap.error("--write requires an interactive terminal and " + ", ".join(WRITES))
    if not 10 <= args.budget <= 600:
        ap.error("--budget must be 10..600 seconds")

    session: XR872Flasher | None = None
    qualified_write = False
    stock = b""

    def confirm(action: str) -> bool:
        if not args.write:
            print("Dry run: nothing written. Add --write to be asked.")
            return False
        if action in PROOF_TEXT:
            print(PROOF_TEXT[action])
        if input(f"Type {action} to proceed: ") != action:
            raise ValueError("Cancelled")
        if session is not None:
            session.require_time(link.SECTOR_RESERVE)
        return True

    try:
        if op == "backup":
            f, _ = connect(args.port, args.entry, args.timeout)
            with f:
                bootstrap.backup(f, args.backup)
            return 0
        stock = bootstrap.load_backup(args.backup)
        print("F13 backup pair verified: supported factory layout, intact slot 0, blank slot 1.")
        image = args.image.read_bytes() if args.image else b""
        if args.image:
            bootstrap.require_artifact(image, args.sha256)
        if op == "inspect":
            bootstrap.inspect(args.backup, stock, image if args.image else None, args.sha256)
            return 0
        protected = op in STOCK_TRANSITIONS
        if op in ("stage", "activate"):
            mode = bootstrap._image_mode(image)
            protected = op == "activate" and mode != "trial"
        if op in ("promote", "refresh-production", "adopt-ota"):
            bootstrap.validate_image(image)
        if op == "demote" and bootstrap._image_mode(image) != "guarded":
            raise ValueError("Demotion requires the exact previous guarded image")
        if args.write and op in ("stage", "activate", "demote", *TRANSITIONS):
            state = bootstrap.load_state(args.backup, stock)
            proof = bootstrap.recovery_proof(state, args.recovery)
            if protected:
                if args.entry != "stock":
                    raise ValueError(
                        "Start a fresh stock session, not an existing download session"
                    )
                if op == "activate" and not args.production_from_stock:
                    raise ValueError("Persistent activation requires --production-from-stock")
                if not args.fast:
                    raise ValueError(
                        "Use --fast after two link-check sessions; refusing slow persistent write"
                    )
                link.require_qualified(state, args.port)
                qualified_write = True
            if op == "stage" and args.recovery == "external" and not confirm(proof):
                return 1
        deadline = time.monotonic() + link.SESSION_SECONDS
        f, reenumerated = connect(args.port, args.entry, args.timeout)
        with f:
            if args.write or args.fast:
                session = f
                f.deadline = deadline
                f.require_time()
            if args.fast:
                # The CH340 can need a second sync byte after the rate
                # change. This is negotiation only: never retry a payload.
                if not f.change_baud(FAST_BAUD) or not f.sync(attempts=5, timeout_per=0.2):
                    raise OSError("Fast serial link not verified; power cycle before reconnecting")
                bootstrap.check_device(f)
                if f.ser.baudrate != FAST_BAUD:
                    raise OSError("Unexpected USB baud rate")
            if op == "link-check":
                link.qualify(f, args.backup, stock, args.port)
                return 0
            if protected:
                link.check_protected(f, stock)
            # Adoption must not change even the host journal before consent.
            if op == "status" or (args.write and op != "adopt-ota"):
                if args.entry == "catch" and reenumerated:
                    bootstrap.record_entry(f, args.backup, stock, "catch")
                elif args.entry == "catch":
                    print("No verified stock-to-ROM transition: not recorded as recovery proof")
                elif args.entry == "rescue":
                    bootstrap.record_entry(f, args.backup, stock, "rescue")
            operation_deadline = time.monotonic() + args.budget

            def reserve(steps: int) -> None:
                link.reserve_transition(f, steps, operation_deadline - time.monotonic())

            if op == "status":
                bootstrap.status(f, args.backup, stock)
            elif op == "stage":
                bootstrap.stage(
                    f, args.backup, stock, image, args.sha256, confirm=confirm, budget=args.budget
                )
            elif op == "activate":
                bootstrap.activate(
                    f,
                    args.backup,
                    stock,
                    image,
                    args.sha256,
                    recovery=args.recovery,
                    production_from_stock=args.production_from_stock,
                    dry_run=not args.write,
                    confirm=confirm,
                )
            elif op == "adopt-ota":
                transition.adopt_ota(
                    f,
                    args.backup,
                    stock,
                    image,
                    args.sha256,
                    recovery=args.recovery,
                    dry_run=not args.write,
                    confirm=confirm,
                )
            elif op in ("select-one", "select-zero"):
                transition.select_slot(
                    f,
                    args.backup,
                    stock,
                    image,
                    args.sha256,
                    slot=int(op == "select-one"),
                    recovery=args.recovery,
                    dry_run=not args.write,
                    confirm=confirm,
                )
            elif op == "demote":
                complete = transition.demote(
                    f,
                    args.backup,
                    stock,
                    image,
                    args.sha256,
                    recovery=args.recovery,
                    dry_run=not args.write,
                    confirm=confirm,
                    budget=args.budget,
                    reserve=reserve,
                )
                if args.write and not complete:
                    return 2
            elif op in TRANSITIONS:
                complete = transition.replace_inactive(
                    f,
                    args.backup,
                    stock,
                    image,
                    args.sha256,
                    operation=op,
                    reserve=reserve if protected else None,
                    recovery=args.recovery,
                    dry_run=not args.write,
                    confirm=confirm,
                    budget=args.budget,
                )
                if args.write and not complete:
                    return 2
            elif op == "rescue-selector":
                bootstrap.rescue_selector(f, args.backup, stock, confirm=confirm)
            else:
                bootstrap.restore(
                    f, args.backup, stock, confirm=confirm, image=image, budget=args.budget
                )
    except (ValueError, OSError, EOFError) as e:
        if stock and isinstance(e, OSError) and (op == "link-check" or qualified_write):
            link.invalidate(args.backup, stock)
        print(f"Stopped: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
