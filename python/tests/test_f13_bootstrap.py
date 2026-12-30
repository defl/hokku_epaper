"""Synthetic NOR: the factory app and loader must survive every interruption.

``Nor`` is the BROM as the installer sees it. It can lose contact at any
numbered command, after doing none, part or all of that command's work, and
then refuses everything until a new session (``reconnect``)."""

from __future__ import annotations

import hashlib
import shutil
import struct
import sys
import zlib
from pathlib import Path
from typing import cast

import pytest
from serial import Serial

from hokku.common.xr872 import slots
from hokku.common.xr872.flasher import ERASE_TYPE_4K, XR872Flasher, frame_getflashid
from hokku.common.xr872.identity import StockIdentity
from hokku.screens.bigme_f13 import bootstrap as b
from hokku.screens.bigme_f13 import transition

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

import f13_setup

YES = lambda _: True  # noqa: E731
NO = lambda _: False  # noqa: E731
QUIET = lambda _: None  # noqa: E731
SLOT1_FACTORY = b.build_fdcm(1).ljust(b.OTA_SIZE, b"\xff")


def _complement(data):
    return 0xFFFF - sum(struct.unpack(f"<{len(data) // 2}H", data)) % 65536


def make_image(factory=False, trial=False, board=b"bigme_f13", version=4, app_tail=b""):
    payload = (
        b"F13. =F13& 2.2.8"
        if factory
        else b"HOKKU_TARGET:" + board + b";\x00HOKKU_TRIAL:" + (b"1" if trial else b"0") + b";\x00"
    ) + app_tail
    sections = [(0, b.BOOT, b"loader"), (b.BL_SIZE, b.APP, payload)]
    if factory:
        sections += [(0x28000, b.XIP, b"code"), (0x29000, b.PSRAM, b"pr")]
    else:
        sections.append((0x13000, b.XIP, b"code"))
    sections += [(0x30000 + i * 512, sid, b"fw") for i, sid in enumerate(b.WLAN)]
    blob = bytearray(b"\xff" * (b.FLASH_BYTES if factory else 0x30442))
    for i, (off, sid, data) in enumerate(sections):
        data += b"\x00" * (len(data) % 2)
        nxt = b.END if i == len(sections) - 1 else sections[i + 1][0]
        h = bytearray(64)
        struct.pack_into(
            "<4sIHH7I",
            h,
            0,
            b"AWIH",
            version if not off else 4,
            0,
            _complement(data),
            len(data),
            0x201000,
            0x201101,
            len(data),
            2 if sid == b.XIP else 1,
            nxt,
            sid,
        )
        if not off:
            struct.pack_into("<3I", h, 40, 0x1000FF, b.OTA_ADDR, 0xFFFF05FC)
        struct.pack_into("<H", h, 8, _complement(h))
        blob[off : off + 64 + len(data)] = h + data
    if factory:
        blob[b.OTA_ADDR : b.OTA_ADDR + 512] = slots.build_fdcm(0)
    return bytes(blob)


class Nor(XR872Flasher):
    def __init__(self, data, *, fail_at=None, effect="none"):
        self.data = bytearray(data)
        self.changes = []
        self.corrupt = False
        self.ops = 0
        self.fail_at = fail_at
        self.effect = effect
        self.lost = False
        self.late_writes = 0  # writes attempted after contact was lost
        self.log = []

    def reconnect(self):
        self.lost, self.fail_at, self.ops = False, None, 0

    def _fault(self, kind, addr=None):
        if self.lost:
            self.late_writes += kind in ("erase", "write")
            return "lost"
        self.ops += 1
        self.log.append((kind, addr))
        if self.ops == self.fail_at:
            self.lost = True
            return "fault"
        return None

    def get_flash_jedec(self):
        return None if self._fault("jedec") else b.JEDEC

    def read_sector(self, addr, length):
        assert addr % 512 == length % 512 == 0
        if self._fault("read", addr):
            return None
        return bytes(self.data[addr : addr + length])

    def erase_flash(self, addr, etype=3):
        assert etype == ERASE_TYPE_4K and addr % 4096 == 0
        fault = self._fault("erase", addr)
        if fault == "lost":
            return False
        if fault and self.effect == "partial":
            self.data[addr : addr + 4096 : 2] = b"\xff" * 2048
        elif not fault or self.effect == "full":
            self.data[addr : addr + 4096] = b"\xff" * 4096
        self.changes.append(addr)
        return not fault

    def write_sector(self, addr, data):
        assert addr % 512 == len(data) % 512 == 0
        assert self.data[addr : addr + len(data)].count(255) == len(data)
        fault = self._fault("write", addr)
        if fault == "lost":
            return False
        size = len(data) // 4 if fault and self.effect == "partial" else len(data)
        if fault and self.effect == "none":
            size = 0
        self.data[addr : addr + size] = data[:size]
        self.changes.append(addr)
        if self.corrupt:
            self.data[addr] ^= 1
        return not fault


@pytest.fixture
def stock(monkeypatch):
    monkeypatch.setattr(b, "LOADER_SHA256", hashlib.sha256(b"loader").hexdigest())
    return make_image(factory=True)


def pair(tmp_path, stock, name="pair"):
    folder = tmp_path / name
    folder.mkdir()
    for n in (1, 2):
        (folder / f"stock{n}.bin").write_bytes(stock)
    return folder


def sha(image):
    return hashlib.sha256(image).hexdigest()


def catch_session(device, absent=True):
    """Simulate the application, USB enumeration and ROM on a single physical NOR."""
    first, second = Port(), Port()
    events = iter([first, None, second])

    def open_port():
        event = next(events)
        if event is not None:
            return cast(Serial, event)
        if absent:
            raise b.PortAbsent("absent")
        raise OSError("busy")

    def hammer(ser, duration):
        if ser is first:
            raise OSError("serial disconnect")
        return True

    with pytest.MonkeyPatch.context() as patch:
        patch.setattr(b, "identify_stock", lambda ser: StockIdentity("bigme_f13", "2.2.8"))
        patch.setattr(b, "hammer_sync", hammer)
        patch.setattr(b, "XR872Flasher", lambda ser: device)
        patch.setattr(device, "sync", lambda **kwargs: True)
        return b.catch_brom(open_port, report=QUIET, sleep=lambda _: None)


def prove(device, folder, stock):
    for _ in range(b.RECOVERY_PROOFS):
        catch_session(device)
        b.record_entry(device, folder, stock, "catch", report=QUIET)


def staged(stock, tmp_path, image, name="base"):
    device, folder = Nor(stock), pair(tmp_path, stock, name)
    assert b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
    return device, folder


def trial_boots(device):
    """What the trial's SRAM startup does: append a verified slot 0 entry."""
    device.data[b.OTA_ADDR + 8] = 0xFC
    struct.pack_into("<HH", device.data, b.OTA_ADDR + 136, 0x5555, 0x9669)


def outside_slot1_unchanged(device, stock, selector=None):
    assert device.data[: b.OTA_ADDR] == stock[: b.OTA_ADDR]
    if selector is not None:
        assert device.data[b.OTA_ADDR : b.SLOT1_APP] == selector
    assert device.data[b.SYSINFO_ADDR :] == stock[b.SYSINFO_ADDR :]


def never_partly_loadable(device, chain):
    """A slot 1 app section that would pass the loader's checks implies the
    whole candidate is in place."""
    first = 64 + struct.unpack_from("<I", chain, 12)[0]
    live = bytes(device.data[b.SLOT1_APP : b.SLOT1_APP + len(chain)])
    if live[:first] == chain[:first]:
        assert live == chain


# ── Backup, validation ───────────────────────────────────────────────────────


def test_two_independent_backups_then_trial_and_stock_return(stock, tmp_path):
    device = Nor(stock)
    folder = tmp_path / "pair"
    b.backup(device, folder, report=QUIET)
    assert b.load_backup(folder) == stock
    image = make_image(trial=True)
    assert not b.stage(device, folder, stock, image, sha(image), confirm=NO, report=QUIET)
    assert not device.changes
    assert b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
    assert device.data[: b.SLOT1_APP] == stock[: b.SLOT1_APP]
    prove(device, folder, stock)
    assert b.activate(
        device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
    )
    assert device.data[: b.OTA_ADDR] == stock[: b.OTA_ADDR]
    assert device.data[b.SYSINFO_ADDR :] == stock[b.SYSINFO_ADDR :]
    assert slots.parse_cfg(bytes(device.data[b.OTA_ADDR : b.SLOT1_APP])) == (1, True)
    trial_boots(device)
    assert b.restore(device, folder, stock, confirm=YES, report=QUIET)
    assert slots.parse_cfg(bytes(device.data[b.OTA_ADDR : b.SLOT1_APP])) == (0, True)
    assert device.data[b.SLOT1_APP : b.SYSINFO_ADDR] == stock[b.SLOT1_APP : b.SYSINFO_ADDR]
    assert not (folder / b.STAGED_NAME).exists()
    assert b.load_state(folder, stock)["stage"] is None


def test_trial_and_other_models_never_served_as_production(stock):
    b.validate_image(make_image())
    assert b.image_is_trial(make_image(trial=True))
    assert not b.image_is_trial(make_image())
    for image in (
        make_image(trial=True),
        make_image(board=b"bigme_f7"),
        make_image()[:-1],
        make_image() + b"junk",
        stock,
    ):
        with pytest.raises(ValueError):
            b.validate_image(image)


def test_factory_boot_header_below_version_2_is_refused(stock, monkeypatch):
    with pytest.raises(ValueError, match="version"):
        b.validate_backup(make_image(factory=True, version=1))


def test_artifact_must_match_the_pinned_sha256():
    image = make_image(trial=True)
    assert b.require_artifact(image, sha(image).upper()) == sha(image)
    for pin in (None, "", sha(image)[:-1], sha(make_image())):
        with pytest.raises(ValueError, match="SHA-256"):
            b.require_artifact(image, pin)


def test_f7_flasher_stops_on_f13_even_when_identity_asleep(stock):
    device = Nor(stock)
    with pytest.raises(SystemExit):
        slots.flash_slot(device, make_image(board=b"bigme_f7"), slot=1)
    assert not device.changes


def test_jedec_is_in_the_four_bytes_after_ack(monkeypatch):
    f = XR872Flasher.__new__(XR872Flasher)
    monkeypatch.setattr(f, "_send_cmd", lambda _: bytes.fromhex("42524f4d06021e4200000004"))
    monkeypatch.setattr(f, "_read_exact", lambda n: bytes.fromhex("0b401700")[:n])
    assert f.get_flash_jedec() == bytes.fromhex("0b4017")
    assert f.get_flash_id() == 0x0B
    monkeypatch.setattr(f, "_read_exact", lambda n: b"\x0b\x40")
    assert f.get_flash_jedec() is None


# ── Staging ──────────────────────────────────────────────────────────────────


@pytest.mark.parametrize("address", [0, b.BL_SIZE + 64, b.OTA_ADDR + 8, b.SLOT1_APP + b.SEC])
def test_unexpected_live_content_never_erased(stock, tmp_path, address):
    device = Nor(stock)
    device.data[address] ^= 1
    image = make_image()
    with pytest.raises(ValueError):
        b.stage(device, pair(tmp_path, stock), stock, image, sha(image), confirm=YES, report=QUIET)
    assert not device.changes


def test_changed_stock_settings_are_reported_not_blocking(stock, tmp_path):
    device = Nor(stock)
    device.data[b.SYSINFO_ADDR] ^= 1
    lines = []
    image = make_image(trial=True)
    assert b.stage(
        device, pair(tmp_path, stock), stock, image, sha(image), confirm=YES, report=lines.append
    )
    assert any("settings" in line for line in lines)
    assert (
        device.data[b.SYSINFO_ADDR : b.SYSINFO_ADDR + b.SEC]
        != stock[b.SYSINFO_ADDR : b.SYSINFO_ADDR + b.SEC]
    )


def test_failed_readback_keeps_stock_selection(stock, tmp_path):
    device = Nor(stock)
    device.corrupt = True
    image = make_image()
    with pytest.raises(ValueError, match="Readback"):
        b.stage(device, pair(tmp_path, stock), stock, image, sha(image), confirm=YES, report=QUIET)
    assert device.data[: b.SLOT1_APP] == stock[: b.SLOT1_APP]
    assert b.SLOT1_APP not in device.changes  # the header sector is never reached


def test_header_sector_is_written_last_and_its_header_block_last_of_all(stock, tmp_path):
    device, _ = staged(stock, tmp_path, make_image(trial=True, app_tail=b"\x01" * 1500))
    writes = [addr for kind, addr in device.log if kind == "write"]
    assert writes[-2:] == [b.SLOT1_APP + 512, b.SLOT1_APP]
    assert all(addr > b.SLOT1_APP for addr in writes[:-1])


def test_header_block_waits_for_the_rest_of_its_sector_to_read_back(stock, tmp_path):
    image = make_image(trial=True, app_tail=b"\x01" * 1500)
    device, folder = Nor(stock), pair(tmp_path, stock)
    real_write = device.write_sector

    def bad_tail(addr, data):
        ok = real_write(addr, data)
        if addr == b.SLOT1_APP + 512:
            device.data[addr] ^= 1
        return ok

    device.write_sector = bad_tail
    with pytest.raises(ValueError, match="header not written"):
        b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
    assert device.data[b.SLOT1_APP : b.SLOT1_APP + 512] == b"\xff" * 512


@pytest.mark.parametrize("effect", ["none", "partial", "full"])
def test_staging_resumes_after_contact_loss_at_every_command(stock, tmp_path, effect):
    image = make_image(trial=True)
    chain = b._chain(image)
    probe, _ = staged(stock, tmp_path, image, "probe")
    for k in range(1, probe.ops + 1):
        device = Nor(stock, fail_at=k, effect=effect)
        folder = pair(tmp_path, stock, f"run{k}")
        with pytest.raises((OSError, ValueError)):
            b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
        assert device.late_writes == 0
        outside_slot1_unchanged(device, stock, stock[b.OTA_ADDR : b.SLOT1_APP])
        never_partly_loadable(device, chain)
        device.reconnect()
        assert b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
        assert device.data[b.SLOT1_APP : b.SLOT1_APP + len(chain)] == chain
        outside_slot1_unchanged(device, stock, stock[b.OTA_ADDR : b.SLOT1_APP])


def test_a_resumed_session_can_itself_be_interrupted(stock, tmp_path):
    image = make_image(trial=True)
    chain = b._chain(image)
    probe, _ = staged(stock, tmp_path, image, "probe")
    writes = [n for n, (kind, _) in enumerate(probe.log, 1) if kind == "write"]
    for first in writes:
        device = Nor(stock, fail_at=first, effect="partial")
        folder = pair(tmp_path, stock, f"first{first}")
        with pytest.raises(OSError):
            b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
        torn, journal = bytes(device.data), (folder / b.STATE_NAME).read_bytes()
        retry = Nor(torn)
        assert b.stage(retry, folder, stock, image, sha(image), confirm=YES, report=QUIET)
        for k in range(1, retry.ops + 1):
            (folder / b.STATE_NAME).write_bytes(journal)
            device = Nor(torn, fail_at=k, effect="partial")
            with pytest.raises((OSError, ValueError)):
                b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
            never_partly_loadable(device, chain)
            device.reconnect()
            assert b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
            assert device.data[b.SLOT1_APP : b.SLOT1_APP + len(chain)] == chain


def test_staging_stops_at_the_budget_and_continues_next_session(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = Nor(stock), pair(tmp_path, stock)
    ticks = iter(range(10_000))
    lines = []
    sessions = 0
    while not b.stage(
        device,
        folder,
        stock,
        image,
        sha(image),
        confirm=YES,
        report=lines.append,
        budget=10,
        clock=lambda: next(ticks),
    ):
        sessions += 1
        assert device.data[b.SLOT1_APP : b.SLOT1_APP + 64] == b"\xff" * 64
    assert sessions >= 2
    assert any("Run stage again" in line for line in lines)
    assert device.data[b.SLOT1_APP : b.SLOT1_APP + 4] == b"AWIH"


def test_unrecorded_slot1_data_is_never_erased(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    (folder / b.STATE_NAME).unlink()  # journal lost: the data is no longer ours
    changes = len(device.changes)
    other = make_image()
    with pytest.raises(ValueError, match="Unrecorded"):
        b.stage(device, folder, stock, other, sha(other), confirm=YES, report=QUIET)
    assert len(device.changes) == changes


def test_another_staged_image_needs_restore_first(stock, tmp_path):
    device, folder = staged(stock, tmp_path, make_image(trial=True))
    other = make_image()
    with pytest.raises(ValueError, match="restore"):
        b.stage(device, folder, stock, other, sha(other), confirm=YES, report=QUIET)


# ── Activation ───────────────────────────────────────────────────────────────


def test_guarded_uses_production_store_gate_but_is_not_ota(stock, tmp_path):
    image = make_image(trial=True, app_tail=b"HOKKU_GUARDED:1; idle=0\0")
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    with pytest.raises(ValueError, match="build mode"):
        b.validate_image(image)
    with pytest.raises(ValueError, match="production-from-stock"):
        b.activate(device, folder, stock, image, sha(image), recovery="catch", confirm=YES)
    device.data[b.STORE] = 0
    with pytest.raises(ValueError, match="Reserved production store"):
        b.activate(
            device,
            folder,
            stock,
            image,
            sha(image),
            recovery="catch",
            production_from_stock=True,
            confirm=YES,
        )
    assert device.data[b.OTA_ADDR : b.SLOT1_APP] == stock[b.OTA_ADDR : b.SLOT1_APP]
    device.data[b.STORE] = 0xFF
    asked = []
    assert b.activate(
        device,
        folder,
        stock,
        image,
        sha(image),
        recovery="catch",
        production_from_stock=True,
        confirm=lambda text: asked.append(text) or True,
    )
    assert asked == ["recovery-proven", "activate-guarded"]
    assert b.load_state(folder, stock)["production"]
    trial_boots(device)
    device.data[b.STORE + 2 * b.SEC] = 0
    with pytest.raises(ValueError, match="outside the guarded"):
        b.restore(device, folder, stock, confirm=YES, report=QUIET)
    assert device.data[b.STORE + 2 * b.SEC] == 0


def installed_guarded(stock, tmp_path):
    guarded = make_image(trial=True, app_tail=b"HOKKU_GUARDED:1; idle=1\0")
    device, folder = staged(stock, tmp_path, guarded)
    prove(device, folder, stock)
    assert b.activate(
        device,
        folder,
        stock,
        guarded,
        sha(guarded),
        recovery="catch",
        production_from_stock=True,
        confirm=YES,
        report=QUIET,
    )
    trial_boots(device)
    legacy = bytearray(172)
    legacy[:5] = b"F13J\x01"
    url = b"http://192.168.1.2/hokku/screen/"
    legacy[5] = len(url)
    legacy[6 : 6 + len(url)] = url
    legacy[70:75] = b"\x03\x08net"
    legacy[104:112] = b"abcdefgh"
    struct.pack_into("<I", legacy, 168, zlib.crc32(legacy[:168]))
    device.data[b.STORE : b.STORE + 172] = legacy
    struct.pack_into("<I", device.data, b.STORE + b.SEC, 0xF13504FB)
    device.changes.clear()
    device.log.clear()
    device.ops = 0
    return device, folder


def transition_to(device, folder, stock, image, op, confirm=YES):
    return transition.replace_inactive(
        device,
        folder,
        stock,
        image,
        sha(image),
        operation=op,
        recovery="catch",
        confirm=confirm,
        report=QUIET,
    )


def select(device, folder, stock, image, slot, confirm=YES):
    return transition.select_slot(
        device,
        folder,
        stock,
        image,
        sha(image),
        slot=slot,
        recovery="catch",
        confirm=confirm,
        report=QUIET,
    )


def fdcm(payload, size):
    bitmap = (size - 9) // (8 * len(payload) + 1) + 1
    header = struct.pack("<IHH", 0xA55A5AA5, bitmap, len(payload))
    return (header + b"\xfe".ljust(bitmap, b"\xff") + payload).ljust(size, b"\xff")


def runtime(device, confirmed, pending=-1):
    rec = bytearray(64)
    struct.pack_into("<II", rec, 0, 0x48535354, 1)
    rec[52:54] = bytes((pending + 1, confirmed + 1))
    struct.pack_into("<I", rec, 56, zlib.crc32(rec[:56]))
    device.data[b.STORE + b.SEC : b.STORE + 3 * b.SEC] = fdcm(rec, 2 * b.SEC)


def production(device, folder, stock, image):
    return b.activate(
        device,
        folder,
        stock,
        image,
        sha(image),
        recovery="catch",
        production_from_stock=True,
        confirm=YES,
        report=QUIET,
    )


def migration(d, marker=0xFC):
    """Real migration ABI, including SDK defaults written before STARTED."""
    guard = d.data[b.STORE : b.STORE + b.SEC]
    d.data[b.STORE + 0x100] = marker
    if marker in (0xF8, 0xF0):
        n = 98 if marker == 0xF0 else 15
        d.data[b.STORE + 70 : b.STORE + 70 + n] = bytes(n)
    defaults = bytearray(236)
    defaults[4:11] = bytes.fromhex("01 04 02 03 04 05 06")
    defaults[224:236] = bytes.fromhex("c0a83301 ffffff00 c0a83301")
    si = bytearray(defaults)
    si[12:15] = b"net"
    si[44:53] = b"\x03abcdefgh"
    journal = bytearray(fdcm(defaults, b.SEC))
    journal[8] = 0xFC
    journal[247:483] = si
    cfg = bytearray(256)
    struct.pack_into("<II", cfg, 0, 0x484B4347, 2)
    cfg[8:72] = guard[6:70]
    cfg[136:145] = b"bigme-f13"
    cfg[200] = 1
    cfg[234:247] = b"255.255.255.0"
    d.data[b.STORE + 3 * b.SEC : b.STORE + 4 * b.SEC] = journal
    d.data[b.STORE + 4 * b.SEC : b.STORE_END] = fdcm(cfg, b.SEC)
    if marker != 0xFE:
        runtime(d, 1)


def promoted(stock, tmp_path, *, migrated=False):
    d, folder = installed_guarded(stock, tmp_path)
    guarded = (folder / b.STAGED_NAME).read_bytes()
    original = bytes(d.data)
    image = make_image(app_tail=b"production" * 800)
    assert transition_to(d, folder, stock, image, "promote")
    if migrated:
        assert production(d, folder, stock, image)
        migration(d)
        assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    d.changes.clear()
    return d, folder, guarded, image, original


def demote(d, folder, stock, guarded, confirm=YES, **kwargs):
    return transition.demote(
        d,
        folder,
        stock,
        guarded,
        sha(guarded),
        confirm=confirm,
        recovery="catch",
        report=QUIET,
        **kwargs,
    )


def enrolled_production(stock, tmp_path):
    image = make_image(app_tail=b"enrolled")
    d, folder = staged(stock, tmp_path, image)
    prove(d, folder, stock)
    assert production(d, folder, stock, image)
    runtime(d, 1)
    d.changes.clear()
    return d, folder, image


def paired(stock, tmp_path):
    d, folder, image = enrolled_production(stock, tmp_path)
    assert transition_to(d, folder, stock, image, "pair-slots")
    d.changes.clear()
    return d, folder, image


@pytest.mark.parametrize("marker", [0xFC, 0xF8, 0xF0])
def test_reactivation_requires_exact_digest_and_recognized_migrated_store(stock, tmp_path, marker):
    d, folder = installed_guarded(stock, tmp_path)
    image = make_image(app_tail=b"production")
    assert transition_to(d, folder, stock, image, "promote")
    assert production(d, folder, stock, image)
    migration(d, marker)
    assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    before = bytes(d.data[b.STORE : b.STORE_END])
    d.changes.clear()
    with pytest.raises(ValueError, match="not the staged"):
        production(d, folder, stock, make_image(app_tail=b"unrelated"))
    for addr in (b.STORE + 6, b.STORE + 0x101, b.STORE + b.SEC + 8, b.STORE_END - 1):
        d.data[addr] ^= 1
        with pytest.raises(ValueError):
            production(d, folder, stock, image)
        d.data[addr] ^= 1
    assert not d.changes
    assert production(d, folder, stock, image)
    assert d.data[b.STORE : b.STORE_END] == before


@pytest.mark.parametrize("legacy", [False, True])
def test_guarded_reactivation_needs_persistent_journal_and_exact_daily(stock, tmp_path, legacy):
    d, folder = installed_guarded(stock, tmp_path)
    guarded = (folder / b.STAGED_NAME).read_bytes()
    before = bytes(d.data)
    state = b.load_state(folder, stock)
    if legacy:
        state.pop("activated")
        b._save_state(folder, state)
    for pos in (
        b.SYSINFO_ADDR + 900,
        b.SLOT1_APP + transition.APP_SIZE - 1,
        b.STORE + 104,
        b.STORE + 0x100,
        b.STORE + b.SEC,
        b.STORE_END - 1,
    ):
        d.data[pos] ^= 1
        with pytest.raises(ValueError):
            production(d, folder, stock, guarded)
        d.data[pos] ^= 1
    for key, value in (("activated", "0" * 64), ("production", False), ("recovery", [])):
        b._save_state(folder, {**state, key: value})
        with pytest.raises(ValueError):
            production(d, folder, stock, guarded)
    b._save_state(folder, state)
    prompts = []

    def activate(answer):
        return b.activate(
            d,
            folder,
            stock,
            guarded,
            sha(guarded),
            recovery="catch",
            production_from_stock=True,
            confirm=lambda text: prompts.append(text) or (answer or text == "recovery-proven"),
            report=QUIET,
        )

    assert not activate(False)
    assert prompts == ["recovery-proven", "reactivate-guarded"]
    assert not d.changes
    assert activate(True)
    assert d.data[: b.OTA_ADDR] == before[: b.OTA_ADDR]
    assert d.data[b.SLOT1_APP :] == before[b.SLOT1_APP :]
    assert d.data[b.OTA_ADDR : b.SLOT1_APP] == SLOT1_FACTORY


def test_confirmation_cannot_swap_the_device_or_private_data(stock, tmp_path):
    d, folder, guarded, image, _ = promoted(stock, tmp_path)

    def swap(prompt):
        if prompt != "recovery-proven":
            d.data[b.SYSINFO_ADDR] ^= 1
        return True

    with pytest.raises(ValueError, match="identity"):
        demote(d, folder, stock, guarded, confirm=swap)
    d.data[b.SYSINFO_ADDR] ^= 1
    with pytest.raises(ValueError, match="identity"):
        b.activate(
            d,
            folder,
            stock,
            image,
            sha(image),
            recovery="catch",
            production_from_stock=True,
            confirm=swap,
            report=QUIET,
        )
    d.data[b.SYSINFO_ADDR] ^= 1

    def change_store(prompt):
        if prompt != "recovery-proven":
            d.data[b.STORE + 0x100] = 0xF0
        return True

    with pytest.raises(ValueError, match="settings changed"):
        demote(d, folder, stock, guarded, confirm=change_store)
    assert not d.changes


def test_guarded_crc_is_not_enough_to_authorize_a_snapshot(stock, tmp_path):
    d, folder = installed_guarded(stock, tmp_path)
    candidate = make_image()
    original = bytes(d.data[b.STORE : b.STORE_END])
    for offset, value in ((70, 0), (71, 64), (6, 0), (77, 65), (0x100, 0xFE), (b.SEC, 1)):
        d.data[b.STORE + offset] = value
        struct.pack_into("<I", d.data, b.STORE + 168, zlib.crc32(d.data[b.STORE : b.STORE + 168]))
        with pytest.raises(ValueError, match="DAILY"):
            transition_to(d, folder, stock, candidate, "promote")
        d.data[b.STORE : b.STORE_END] = original
    assert not d.changes
    assert not (folder / b.GUARDED_STORE).exists()


@pytest.mark.parametrize("sector,cut", [(3, 247), (3, 300), (4, 8), (4, 23), (4, 200)])
def test_started_redo_accepts_only_recognized_torn_migration(stock, tmp_path, sector, cut):
    d, folder, guarded, image, _ = promoted(stock, tmp_path)
    assert production(d, folder, stock, image)
    migration(d, 0xFE)
    start = b.STORE + sector * b.SEC + cut
    d.data[start : b.STORE_END] = b"\xff" * (b.STORE_END - start)
    assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    before = bytes(d.data[b.STORE : b.STORE_END])
    d.changes.clear()
    for pos in (b.STORE + 0x100, b.STORE_END - 1, b.STORE + 3 * b.SEC + 1):
        d.data[pos] ^= 2
        with pytest.raises(ValueError):
            production(d, folder, stock, image)
        with pytest.raises(ValueError):
            demote(d, folder, stock, guarded)
        d.data[pos] ^= 2
    assert not d.changes
    assert not demote(d, folder, stock, guarded, dry_run=True)
    assert production(d, folder, stock, image)
    assert d.data[b.STORE : b.STORE_END] == before


def test_migration_replay_may_append_defaults_after_torn_station(stock, tmp_path):
    d, folder, guarded, _, _ = promoted(stock, tmp_path, migrated=True)
    at = b.STORE + 3 * b.SEC
    default = d.data[at + 11 : at + 247]
    station = d.data[at + 247 : at + 483]
    d.data[at + 8] = 0xE0
    d.data[at + 247 : at + 1191] = station[:63].ljust(236, b"\xff") + default + default + station
    d.data[at + 247 + 45] ^= 1
    with pytest.raises(ValueError, match="station"):
        demote(d, folder, stock, guarded)
    assert not d.changes
    d.data[at + 247 + 45] ^= 1
    assert demote(d, folder, stock, guarded)


def test_promotion_snapshots_before_mutation_and_reserve_can_veto(stock, tmp_path, monkeypatch):
    d, folder = installed_guarded(stock, tmp_path)
    guarded = (folder / b.STAGED_NAME).read_bytes()
    candidate = make_image(app_tail=b"production" * 800)
    store = bytes(d.data[b.STORE : b.STORE_END])
    old = d.erase_flash

    def erase(addr, etype=3):
        journal = b.load_state(folder, stock)
        assert journal["transition"]["pending"]
        for name, data in (
            (b.GUARDED_IMAGE, guarded),
            (b.GUARDED_STORE, store),
            (b.PRODUCTION_IMAGE, candidate),
        ):
            assert (folder / name).read_bytes() == data
            assert (folder / name).stat().st_mode & 0o777 == 0o600
        assert journal["guarded_backup"]["store"] == sha(store)
        assert b"abcdefgh" not in (folder / b.STATE_NAME).read_bytes()
        return old(addr, etype)

    def reject(steps):
        assert steps == 3
        raise TimeoutError("reserve")

    monkeypatch.setattr(d, "erase_flash", erase)
    with pytest.raises(TimeoutError, match="reserve"):
        transition.replace_inactive(
            d,
            folder,
            stock,
            candidate,
            sha(candidate),
            operation="promote",
            confirm=YES,
            recovery="catch",
            report=QUIET,
            reserve=reject,
        )
    assert not d.changes and not (folder / b.GUARDED_STORE).exists()
    assert transition_to(d, folder, stock, candidate, "promote")
    d.changes.clear()
    with pytest.raises(TimeoutError, match="reserve"):
        demote(d, folder, stock, guarded, reserve=reject)
    assert not d.changes and not (folder / b.DEMOTE_SOURCE).exists()


@pytest.mark.parametrize("migrated", [False, True])
def test_demote_preserves_stock_and_requires_separate_guarded_activation(stock, tmp_path, migrated):
    d, folder, guarded, image, original = promoted(stock, tmp_path, migrated=migrated)
    before = bytes(d.data)
    journal = (folder / b.STATE_NAME).read_bytes()
    assert not demote(d, folder, stock, guarded, dry_run=True)
    assert not demote(d, folder, stock, guarded, confirm=lambda s: s == "recovery-proven")
    assert (folder / b.STATE_NAME).read_bytes() == journal and not d.changes
    for pos in (b.BL_SIZE + 111, b.SYSINFO_ADDR + 123, b.SLOT1_APP + transition.APP_SIZE - 1):
        d.data[pos] ^= 1
        with pytest.raises(ValueError):
            demote(d, folder, stock, guarded)
        with pytest.raises(ValueError):
            production(d, folder, stock, image)
        d.data[pos] ^= 1
    with pytest.raises(ValueError):
        demote(d, folder, stock, make_image(trial=True, app_tail=b"HOKKU_GUARDED:1;other"))
    assert not d.changes
    prompts = []
    steps = []
    assert demote(
        d, folder, stock, guarded, confirm=lambda s: prompts.append(s) or True, reserve=steps.append
    )
    assert prompts == ["recovery-proven", "restore-guarded-slot1-and-settings"]
    assert steps == [7 if migrated else 3]
    assert d.changes[0] == d.changes[-1] == b.SLOT1_APP
    assert d.data[: b.SLOT1_APP] == before[: b.SLOT1_APP]
    assert d.data[b.SLOT1_APP :] == original[b.SLOT1_APP :]
    assert (folder / b.STAGED_NAME).read_bytes() == guarded
    assert not (folder / b.GUARDED_STORE).exists() and not (folder / b.DEMOTE_SOURCE).exists()
    assert production(d, folder, stock, guarded)


def test_demote_refuses_unowned_data_and_replaced_credentials(stock, tmp_path):
    d, folder, guarded, _, _ = promoted(stock, tmp_path, migrated=True)
    for marker in (0xFD, 0xF8, 0xF0):
        migration(d, marker)
        with pytest.raises(ValueError):
            demote(d, folder, stock, guarded)
        d.data[b.STORE : b.STORE + b.SEC] = (folder / b.GUARDED_STORE).read_bytes()[: b.SEC]
    migration(d)
    for pos in (
        b.STORE + 0x101,
        b.STORE + b.SEC + 52,
        b.STORE + 3 * b.SEC + 247 + 45,  # alternate PSK before RETIRING became durable
        b.STORE + 4 * b.SEC + 10 + 23,  # alternate URL
        b.STORE_END - 1,
    ):
        d.data[pos] ^= 1
        with pytest.raises(ValueError):
            demote(d, folder, stock, guarded)
        d.data[pos] ^= 1
    state = b.load_state(folder, stock)
    for key, value in (("paired", True), ("recovery", []), ("guarded_backup", None)):
        b._save_state(folder, {**state, key: value})
        with pytest.raises(ValueError):
            demote(d, folder, stock, guarded)
    b._save_state(folder, state)
    d.data[b.OTA_ADDR : b.SLOT1_APP] = SLOT1_FACTORY
    with pytest.raises(ValueError, match="selected"):
        demote(d, folder, stock, guarded)
    d.data[b.OTA_ADDR : b.SLOT1_APP] = stock[b.OTA_ADDR : b.SLOT1_APP]
    backup = folder / b.GUARDED_STORE
    forged = bytearray(backup.read_bytes())
    forged[104] ^= 1
    struct.pack_into("<I", forged, 168, zlib.crc32(forged[:168]))
    backup.write_bytes(forged)
    with pytest.raises(ValueError, match="SHA-256"):
        demote(d, folder, stock, guarded)
    assert not d.changes


@pytest.mark.parametrize("finish", ["promote", "reverse", "demote"])
def test_transition_can_resume_after_staged_file_rename(stock, tmp_path, monkeypatch, finish):
    d, folder = installed_guarded(stock, tmp_path)
    guarded = (folder / b.STAGED_NAME).read_bytes()
    before = bytes(d.data)
    candidate = make_image(app_tail=b"production" * 800)
    if finish == "demote":
        assert transition_to(d, folder, stock, candidate, "promote")
    save = b._save_state

    def interrupt(path, state):
        if not state.get("transition"):
            raise OSError("lost before journal commit")
        save(path, state)

    with monkeypatch.context() as patch:
        patch.setattr(b, "_save_state", interrupt)
        with pytest.raises(OSError, match="journal commit"):
            if finish == "demote":
                demote(d, folder, stock, guarded)
            else:
                transition_to(d, folder, stock, candidate, "promote")
    d.reconnect()
    d.changes.clear()
    if finish == "promote":
        assert transition_to(d, folder, stock, candidate, "promote")
        assert not d.changes
        assert production(d, folder, stock, candidate)
    else:
        assert demote(d, folder, stock, guarded)
        assert d.data == before
        if finish == "demote":
            assert not d.changes


def test_no_guarded_return_snapshot_for_direct_production(stock, tmp_path):
    candidate = make_image(app_tail=b"direct production")
    d, folder = staged(stock, tmp_path, candidate)
    prove(d, folder, stock)
    assert production(d, folder, stock, candidate)
    assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    d.changes.clear()
    with pytest.raises(ValueError, match="No matching"):
        demote(d, folder, stock, make_image(trial=True, app_tail=b"HOKKU_GUARDED:1;"))
    assert not d.changes and not (folder / b.GUARDED_STORE).exists()


@pytest.mark.parametrize("op", ["promote", "demote"])
@pytest.mark.parametrize("effect", ["none", "partial", "full"])
def test_reverse_pending_sector_then_resume_every_mutation(stock, tmp_path, op, effect):
    if op == "promote":
        d, folder = installed_guarded(stock, tmp_path)
        guarded = (folder / b.STAGED_NAME).read_bytes()
        image = make_image(app_tail=b"production" * 800)
        original = bytes(d.data)
    else:
        d, folder, guarded, image, original = promoted(stock, tmp_path, migrated=True)
    before = bytes(d.data)

    def run(unit, path):
        if op == "promote":
            return transition_to(unit, path, stock, image, op)
        return demote(unit, path, stock, guarded)

    probe = Nor(before)
    probe_folder = tmp_path / "probe"
    shutil.copytree(folder, probe_folder)
    assert run(probe, probe_folder)
    for n, (kind, _) in enumerate(probe.log, 1):
        if kind not in ("erase", "write"):
            continue
        work = tmp_path / f"run{n}"
        shutil.copytree(folder, work)
        unit = Nor(before, fail_at=n, effect=effect)
        with pytest.raises(OSError):
            run(unit, work)
        assert unit.late_writes == 0
        assert unit.data[: b.SLOT1_APP] == before[: b.SLOT1_APP]
        assert b.load_state(work, stock)["transition"]["pending"]
        unit.reconnect()
        unit.changes.clear()
        unexpected = b.SLOT1_APP + transition.APP_SIZE - 1
        unit.data[unexpected] = 0
        with pytest.raises(ValueError, match="Unrecognised"):
            demote(unit, work, stock, guarded)
        unit.data[unexpected] = 255
        assert not unit.changes
        assert demote(unit, work, stock, guarded)
        assert unit.data[: b.SLOT1_APP] == before[: b.SLOT1_APP]
        assert unit.data[b.SLOT1_APP :] == original[b.SLOT1_APP :]


def test_refresh_requires_stock_confirmed_source_and_separate_activation(stock, tmp_path):
    d, folder, old = enrolled_production(stock, tmp_path)
    new = make_image(app_tail=b"next production" * 500)
    op = "refresh-production"
    with pytest.raises(ValueError, match="stock slot 0"):
        transition_to(d, folder, stock, new, op)
    assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    d.changes.clear()
    before = bytes(d.data)
    for confirmed, pending in ((0, -1), (1, 0), (-1, -1)):
        runtime(d, confirmed, pending)
        with pytest.raises(ValueError):
            transition_to(d, folder, stock, new, op)
    runtime(d, 1)
    for addr in (b.SYSINFO_ADDR, b.MAX_IMAGE - 1, b.SLOT1_APP + transition.APP_SIZE - 1):
        d.data[addr] ^= 1
        with pytest.raises(ValueError):
            transition_to(d, folder, stock, new, op)
        d.data[addr] ^= 1
    with pytest.raises(ValueError, match="different"):
        transition_to(d, folder, stock, old, op)

    def veto(steps):
        assert steps == 3
        raise TimeoutError("reserve")

    with pytest.raises(TimeoutError, match="reserve"):
        transition.replace_inactive(
            d,
            folder,
            stock,
            new,
            sha(new),
            operation=op,
            recovery="catch",
            confirm=YES,
            reserve=veto,
            report=QUIET,
        )
    assert not d.changes and not (folder / transition.REFRESH_SOURCE).exists()
    prompts = []
    assert transition_to(d, folder, stock, new, op, lambda s: prompts.append(s) or True)
    assert prompts == ["recovery-proven", "replace-production-slot1"]
    assert d.changes[0] == d.changes[-1] == b.SLOT1_APP
    end = b.SLOT1_APP + transition.APP_SIZE
    assert d.data[: b.SLOT1_APP] == before[: b.SLOT1_APP]
    assert d.data[end:] == before[end:]
    assert d.data[b.SLOT1_APP : end] == b._chain(new).ljust(transition.APP_SIZE, b"\xff")
    assert b.load_state(folder, stock)["activated"] == sha(old)
    runtime(d, 0)
    with pytest.raises(ValueError, match="settings changed"):
        production(d, folder, stock, new)
    runtime(d, 1)
    assert production(d, folder, stock, new)
    assert b.load_state(folder, stock)["activated"] == sha(new)
    assert d.data[b.STORE : b.STORE_END] == before[b.STORE : b.STORE_END]


@pytest.mark.parametrize("cut", ["header", "journal"])
def test_refresh_resumes_only_exact_images_and_preserves_guarded_return(
    stock, tmp_path, monkeypatch, cut
):
    d, folder, guarded, old, original = promoted(stock, tmp_path, migrated=True)
    new = make_image(app_tail=b"replacement" * 500)
    before = bytes(d.data)
    op = "refresh-production"
    write = d.write_sector
    save = b._save_state

    def cut_header(addr, data):
        if addr == b.SLOT1_APP:
            d.fail_at, d.effect = d.ops + 1, "partial"
        return write(addr, data)

    def cut_journal(path, state):
        if not state.get("transition"):
            raise OSError("lost before final commit")
        save(path, state)

    with monkeypatch.context() as patch:
        if cut == "header":
            patch.setattr(d, "write_sector", cut_header)
        else:
            patch.setattr(b, "_save_state", cut_journal)
        with pytest.raises(OSError):
            transition_to(d, folder, stock, new, op)
    assert not d.late_writes
    assert d.data[: b.SLOT1_APP] == before[: b.SLOT1_APP]
    assert (
        d.data[b.SLOT1_APP + 512 : b.SLOT1_APP + transition.APP_SIZE]
        == (b._chain(new).ljust(transition.APP_SIZE, b"\xff")[512:])
    )
    d.reconnect()
    d.changes.clear()
    with pytest.raises(ValueError, match="pinned"):
        transition_to(d, folder, stock, old, op)
    for path in (folder / transition.REFRESH_SOURCE, folder / b.GUARDED_STORE):
        saved = path.read_bytes()
        path.write_bytes(new)
        with pytest.raises(ValueError):
            transition_to(d, folder, stock, new, op)
        path.write_bytes(saved)
    for addr in (b.SLOT1_APP + b.SEC, b.STORE + 3 * b.SEC + 247 + 45):
        d.data[addr] ^= 1
        with pytest.raises(ValueError):
            transition_to(d, folder, stock, new, op)
        d.data[addr] ^= 1
    assert not d.changes
    assert transition_to(d, folder, stock, new, op)
    assert d.data[b.STORE : b.STORE_END] == before[b.STORE : b.STORE_END]
    if cut == "journal":
        assert not d.changes
        assert production(d, folder, stock, new)
        assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    assert demote(d, folder, stock, guarded)
    assert d.data[b.SLOT1_APP :] == original[b.SLOT1_APP :]


def install_ota_slot(d, slot, image):
    addr = slots.SLOT_APP[slot]
    d.data[addr : addr + transition.APP_SIZE] = b._chain(image).ljust(transition.APP_SIZE, b"\xff")


def adopt(d, folder, stock, image, confirm=YES, **kwargs):
    return transition.adopt_ota(
        d,
        folder,
        stock,
        image,
        sha(image),
        recovery="catch",
        confirm=confirm,
        report=QUIET,
        **kwargs,
    )


@pytest.mark.parametrize("active", [0, 1])
def test_adopt_quarantined_ota_only_from_confirmed_slot_then_repair(stock, tmp_path, active):
    d, folder, enrolled = enrolled_production(stock, tmp_path)
    image = make_image(app_tail=b"wireless update")
    install_ota_slot(d, active, image)
    peer = slots.SLOT_APP[1 - active]
    d.data[peer : peer + b.SEC] = b.BLANK
    d.data[b.OTA_ADDR : b.SLOT1_APP] = b.build_fdcm(active).ljust(b.OTA_SIZE, b"\xff")
    runtime(d, active)
    with pytest.raises(ValueError):
        adopt(d, folder, stock, image)
    runtime(d, 1 - active, active)
    with pytest.raises(ValueError, match="not the confirmed"):
        adopt(d, folder, stock, image)
    runtime(d, active, 1 - active)
    with pytest.raises(ValueError, match="Confirmed OTA source"):
        adopt(d, folder, stock, enrolled)
    assert not b.load_state(folder, stock).get("paired")
    assert adopt(d, folder, stock, image)
    assert not d.changes
    assert transition_to(d, folder, stock, image, "repair-slot")
    if active == 0:
        assert select(d, folder, stock, image, 1)
    assert transition_to(d, folder, stock, image, "restore-factory")
    assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    assert b.restore(d, folder, stock, confirm=YES, report=QUIET)
    assert d.data == stock


def test_adopt_ota_validates_peer_and_never_promotes_it_to_tested(stock, tmp_path):
    d, folder, old = enrolled_production(stock, tmp_path)
    with pytest.raises(ValueError):
        adopt(d, folder, stock, old)  # OEM is not OTA evidence.
    source = make_image(app_tail=b"selected")
    peer = make_image(app_tail=b"another version")
    install_ota_slot(d, 0, source)
    d.data[b.OTA_ADDR : b.SLOT1_APP] = stock[b.OTA_ADDR : b.SLOT1_APP]
    runtime(d, 0)
    install_ota_slot(d, 1, make_image(trial=True))
    with pytest.raises(ValueError, match="build mode"):
        adopt(d, folder, stock, source)
    install_ota_slot(d, 1, peer)
    journal = (folder / b.STATE_NAME).read_bytes()
    for addr in (
        0,
        b.SYSINFO_ADDR,
        b.MAX_IMAGE - 1,
        b.SLOT1_APP + transition.APP_SIZE - 1,
        b.STORE + b.SEC + 24 + 56,
    ):
        d.data[addr] ^= 1
        with pytest.raises(ValueError):
            adopt(d, folder, stock, source)
        d.data[addr] ^= 1

    def swap(action):
        if action == "adopt-ota":
            d.data[b.SYSINFO_ADDR] ^= 1
        return True

    with pytest.raises(ValueError, match="identity"):
        adopt(d, folder, stock, source, swap)
    d.data[b.SYSINFO_ADDR] ^= 1
    assert (folder / b.STATE_NAME).read_bytes() == journal
    assert adopt(d, folder, stock, source)
    with pytest.raises(ValueError, match="not a tested"):
        select(d, folder, stock, peer, 1)
    assert not d.changes


@pytest.mark.parametrize("active", [0, 1])
@pytest.mark.parametrize("target", ["blank", "foreign", "pending"])
def test_ota_repair_resumes_then_returns_to_stock(stock, tmp_path, active, target):
    d, folder, enrolled = paired(stock, tmp_path)
    image = make_image(app_tail=b"confirmed ota" * 120)
    source, peer = slots.SLOT_APP[active], slots.SLOT_APP[1 - active]
    chain = b._chain(image).ljust(transition.APP_SIZE, b"\xff")
    d.data[source : source + len(chain)] = chain
    d.data[b.OTA_ADDR : b.SLOT1_APP] = b.build_fdcm(active).ljust(b.OTA_SIZE, b"\xff")
    runtime(d, active, 1 - active if target == "pending" else -1)
    if target == "blank":
        d.data[peer : peer + len(chain)] = b"\xff" * len(chain)
    elif target == "foreign":
        d.data[peer + len(chain) - 1] = 0  # stale OTA data deep in the owned region
        d.data[peer : peer + 4] = b"junk"
    else:
        # Even a valid, previously tested image must not be selected while pending.
        if active == 0:
            with pytest.raises(ValueError, match="pending"):
                select(d, folder, stock, enrolled, 1)
        d.data[b.OTA_ADDR : b.SLOT1_APP] = b.build_fdcm(1 - active).ljust(b.OTA_SIZE, b"\xff")
        with pytest.raises(ValueError, match="not confirmed"):
            transition_to(d, folder, stock, enrolled, "repair-slot")
        assert select(d, folder, stock, image, active)
        d.changes.clear()
    with pytest.raises(ValueError, match="Selected fallback"):
        transition_to(d, folder, stock, enrolled, "repair-slot")
    assert not transition_to(d, folder, stock, image, "repair-slot", NO)
    assert not d.changes
    before = bytes(d.data)
    original = d.write_sector

    def cut_header(addr, data):
        if addr == peer:
            d.fail_at, d.effect = d.ops + 1, "partial"
        return original(addr, data)

    d.write_sector = cut_header
    with pytest.raises(OSError):
        transition_to(d, folder, stock, image, "repair-slot")
    assert not d.late_writes
    assert d.data[peer + 512 : peer + len(chain)] == chain[512:]
    d.write_sector = original
    d.reconnect()
    with pytest.raises(ValueError, match="pinned"):
        transition_to(d, folder, stock, enrolled, "repair-slot")
    d.data[peer + 2 * b.SEC] ^= 1
    with pytest.raises(ValueError, match="Unrecognised"):
        transition_to(d, folder, stock, image, "repair-slot")
    d.data[peer + 2 * b.SEC] ^= 1
    asked = []
    assert transition_to(d, folder, stock, image, "repair-slot", lambda s: asked.append(s) or True)
    assert asked == ["recovery-proven", f"replace-inactive-slot{1 - active}"]
    assert d.changes[-1] == peer
    assert d.data[peer : peer + len(chain)] == chain
    assert d.data[:peer] == before[:peer]
    assert d.data[peer + len(chain) :] == before[peer + len(chain) :]
    if not active:
        assert select(d, folder, stock, image, 1)
    # Interrupt reconstructing factory after slot 0's production header is gone.
    peer = b.BL_SIZE
    d.write_sector = cut_header
    with pytest.raises(OSError):
        transition_to(d, folder, stock, image, "restore-factory")
    d.write_sector = original
    d.reconnect()
    b.record_entry(d, folder, stock, "rescue", report=QUIET)
    assert transition_to(d, folder, stock, image, "restore-factory")
    assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    assert b.restore(d, folder, stock, confirm=YES, report=QUIET)
    assert d.data == stock


@pytest.mark.parametrize("confirmed", [0, 1])
def test_paired_rescue_survives_torn_selector_and_requires_recovery(stock, tmp_path, confirmed):
    d, folder, image = paired(stock, tmp_path)
    runtime(d, confirmed, 1 - confirmed)
    d.data[b.OTA_ADDR : b.SLOT1_APP] = bytes(b.OTA_SIZE)
    b.record_entry(d, folder, stock, "rescue", report=QUIET)
    assert b.status(d, folder, stock, report=QUIET) == "invalid"
    with pytest.raises(ValueError):
        transition_to(d, folder, stock, image, "repair-slot")
    with pytest.raises(ValueError):
        select(d, folder, stock, image, 1 - confirmed)
    assert not d.changes
    before = bytes(d.data)
    assert select(d, folder, stock, image, confirmed)
    assert d.data[: b.OTA_ADDR] == before[: b.OTA_ADDR]
    assert d.data[b.SLOT1_APP :] == before[b.SLOT1_APP :]
    runtime(d, confirmed, confirmed)
    with pytest.raises(ValueError, match="pending"):
        transition_to(d, folder, stock, image, "repair-slot")
    state = b.load_state(folder, stock)
    state["recovery"] = [{"entry": "catch", "at": str(n)} for n in range(2)]
    b._save_state(folder, state)
    with pytest.raises(ValueError, match="Recovery not proven"):
        transition_to(d, folder, stock, image, "repair-slot")


def test_guarded_promotion_and_reversible_pair(stock, tmp_path):
    d, folder = installed_guarded(stock, tmp_path)
    image = make_image(app_tail=b"production")
    before = bytes(d.data)
    assert not transition_to(d, folder, stock, image, "promote", NO) and not d.changes
    assert transition_to(d, folder, stock, image, "promote")
    assert (
        d.data[: b.SLOT1_APP] == before[: b.SLOT1_APP]
        and d.data[b.SYSINFO_ADDR :] == before[b.SYSINFO_ADDR :]
    )
    assert d.changes[-1] == b.SLOT1_APP
    assert b.activate(
        d,
        folder,
        stock,
        image,
        sha(image),
        recovery="catch",
        production_from_stock=True,
        confirm=YES,
        report=QUIET,
    )
    d.changes.clear()
    with pytest.raises(ValueError, match="runtime state"):
        transition_to(d, folder, stock, image, "pair-slots")
    assert not d.changes
    at = b.STORE + b.SEC
    struct.pack_into("<IHH", d.data, at, 0xA55A5AA5, 16, 64)
    d.data[at + 8] = 0xFE
    rec = bytearray(64)
    struct.pack_into("<II", rec, 0, 0x48535354, 1)
    rec[53] = 2
    struct.pack_into("<I", rec, 56, zlib.crc32(rec[:56]))
    d.data[at + 24 : at + 88] = rec
    d.data[at + 24 + 52] = 1
    with pytest.raises(ValueError, match="confirmation"):
        transition_to(d, folder, stock, image, "pair-slots")
    d.data[at + 24 + 52] = 0
    assert not transition_to(
        d, folder, stock, image, "pair-slots", lambda s: s != "replace-factory-slot0"
    )
    assert not d.changes
    fallback = bytes(d.data[b.OTA_ADDR :])
    assert transition_to(d, folder, stock, image, "pair-slots")
    assert d.data[b.OTA_ADDR :] == fallback and d.data[: b.BL_SIZE] == stock[: b.BL_SIZE]
    assert (
        d.data[b.BL_SIZE : b.MAX_IMAGE] == d.data[b.SLOT1_APP : b.SLOT1_APP + transition.APP_SIZE]
    )
    assert d.changes[-1] == b.BL_SIZE
    d.data[b.OTA_ADDR : b.SLOT1_APP] = stock[b.OTA_ADDR : b.SLOT1_APP]
    with pytest.raises(ValueError, match="selected slot"):
        transition_to(d, folder, stock, image, "restore-factory")
    assert select(d, folder, stock, image, 1)
    assert transition_to(d, folder, stock, image, "restore-factory")
    assert d.data[: b.OTA_ADDR] == stock[: b.OTA_ADDR] and d.data[b.OTA_ADDR :] == fallback
    assert b.rescue_selector(d, folder, stock, confirm=YES, report=QUIET)
    assert b.restore(d, folder, stock, confirm=YES, report=QUIET)
    assert d.data == stock


@pytest.mark.parametrize("effect", ["none", "partial", "full"])
def test_interrupted_promotion_preserves_stock_and_never_trusts_unrelated_data(
    stock, tmp_path, effect
):
    d, folder = installed_guarded(stock, tmp_path)
    image = make_image(app_tail=b"production")
    before = bytes(d.data)
    original_write = d.write_sector

    def fault(addr, data):
        if addr == b.SLOT1_APP:
            d.fail_at = d.ops + 1
            d.effect = effect
        return original_write(addr, data)

    d.write_sector = fault
    with pytest.raises(OSError):
        transition_to(d, folder, stock, image, "promote")
    assert d.late_writes == 0 and d.data[: b.SLOT1_APP] == before[: b.SLOT1_APP]
    d.write_sector = original_write
    d.reconnect()
    d.data[b.SLOT1_APP + 2 * b.SEC] = 0
    with pytest.raises(ValueError, match="Unrecognised"):
        transition_to(d, folder, stock, image, "promote")
    d.data[b.SLOT1_APP + 2 * b.SEC] = 255
    assert transition_to(d, folder, stock, image, "promote")
    assert d.data[b.SLOT1_APP : b.SLOT1_APP + len(b._chain(image))] == b._chain(image)
    assert d.data[b.SYSINFO_ADDR :] == before[b.SYSINFO_ADDR :]


def test_activation_needs_recorded_or_declared_recovery(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    with pytest.raises(ValueError, match="Recovery not proven"):
        b.activate(
            device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
        )
    b.record_entry(device, folder, stock, "rescue", report=QUIET)  # not independent
    catch_session(device)
    b.record_entry(device, folder, stock, "catch", report=QUIET)
    with pytest.raises(ValueError, match="No fresh"):
        b.record_entry(device, folder, stock, "catch", report=QUIET)
    with pytest.raises(ValueError, match="1 of 2"):
        b.activate(
            device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
        )
    asked = []
    assert b.activate(
        device,
        folder,
        stock,
        image,
        sha(image),
        recovery="external",
        confirm=lambda a: asked.append(a) or True,
        report=QUIET,
    )
    assert asked == ["external-recovery-tested-twice", "activate-trial"]
    assert device.data[b.OTA_ADDR : b.SLOT1_APP] == SLOT1_FACTORY


def test_dry_run_activation_writes_nothing(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    changes = len(device.changes)
    assert not b.activate(
        device, folder, stock, image, sha(image), recovery="catch", confirm=NO, report=QUIET
    )
    assert len(device.changes) == changes


def test_production_from_stock_is_a_separate_gate(stock, tmp_path):
    image = make_image()
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    with pytest.raises(ValueError, match="production-from-stock"):
        b.activate(
            device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
        )
    asked = []
    assert b.activate(
        device,
        folder,
        stock,
        image,
        sha(image),
        recovery="catch",
        production_from_stock=True,
        confirm=lambda a: asked.append(a) or True,
        report=QUIET,
    )
    assert asked == ["recovery-proven", "activate-production"]
    assert b.load_state(folder, stock)["production"]


def test_activation_needs_the_exact_staged_artifact(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    with pytest.raises(ValueError, match="SHA-256"):
        b.activate(
            device,
            folder,
            stock,
            image,
            sha(image)[:12],
            recovery="catch",
            confirm=YES,
            report=QUIET,
        )
    other = make_image()
    with pytest.raises(ValueError, match="not the staged one"):
        b.activate(
            device, folder, stock, other, sha(other), recovery="catch",
            production_from_stock=True, confirm=YES, report=QUIET,
        )  # fmt: skip
    assert device.data[b.OTA_ADDR : b.SLOT1_APP] == stock[b.OTA_ADDR : b.SLOT1_APP]


def test_activation_revalidates_slot0_and_candidate_before_the_selector(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    device.data[0x100000] ^= 1  # deep inside stock slot 0
    with pytest.raises(ValueError, match="Stock slot 0"):
        b.activate(
            device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
        )
    device.data[0x100000] ^= 1
    xip = b.SLOT1_APP + 0x13000 - b.BL_SIZE + 64
    device.data[xip] = 0xFF  # a later change in slot 1 that a torn erase could explain
    with pytest.raises(ValueError, match="Run stage again"):
        b.activate(
            device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
        )
    assert device.data[b.OTA_ADDR : b.SLOT1_APP] == stock[b.OTA_ADDR : b.SLOT1_APP]
    assert b.stage(device, folder, stock, image, sha(image), confirm=YES, report=QUIET)
    assert b.activate(
        device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
    )


@pytest.mark.parametrize("effect", ["none", "partial", "full"])
def test_interrupted_activation_is_repaired_by_selector_rescue(stock, tmp_path, effect):
    image = make_image(trial=True)
    base, base_folder = staged(stock, tmp_path, image)
    prove(base, base_folder, stock)
    probe = Nor(base.data)
    folder = tmp_path / "probe"
    shutil.copytree(base_folder, folder)
    assert b.activate(
        probe, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
    )
    slot1 = bytes(base.data[b.SLOT1_APP : b.SYSINFO_ADDR])
    kinds = set()
    for k in range(1, probe.ops + 1):
        device = Nor(base.data, fail_at=k, effect=effect)
        folder = tmp_path / f"run{k}"
        shutil.copytree(base_folder, folder)
        with pytest.raises((OSError, ValueError)):
            b.activate(
                device,
                folder,
                stock,
                image,
                sha(image),
                recovery="catch",
                confirm=YES,
                report=QUIET,
            )
        assert device.late_writes == 0
        outside_slot1_unchanged(device, stock)
        selector = bytes(device.data[b.OTA_ADDR : b.SLOT1_APP])
        kind = b.selector_kind(selector, stock)
        kinds.add(kind)
        assert kind != "slot1" or selector == SLOT1_FACTORY
        device.reconnect()
        assert b.status(device, folder, stock, report=QUIET) == kind
        changes = len(device.changes)
        assert b.rescue_selector(device, folder, stock, confirm=YES, report=QUIET)
        assert set(device.changes[changes:]) <= {b.OTA_ADDR}
        assert device.data[b.OTA_ADDR : b.SLOT1_APP] == stock[b.OTA_ADDR : b.SLOT1_APP]
        assert device.data[b.SLOT1_APP : b.SYSINFO_ADDR] == slot1
    assert "factory" in kinds and (effect == "none" or kinds & {"blank", "invalid"})


def test_selector_rescue_refuses_without_an_intact_stock_slot0(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    device.data[b.OTA_ADDR : b.SLOT1_APP] = b"\x00" * b.OTA_SIZE
    device.data[0x100000] ^= 1
    changes = len(device.changes)
    with pytest.raises(ValueError, match="Stock slot 0"):
        b.rescue_selector(device, folder, stock, confirm=YES, report=QUIET)
    assert len(device.changes) == changes


# ── Restore ──────────────────────────────────────────────────────────────────


def test_restore_needs_stock_selected_first(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    assert b.activate(
        device, folder, stock, image, sha(image), recovery="catch", confirm=YES, report=QUIET
    )
    with pytest.raises(ValueError, match="rescue-selector"):
        b.restore(device, folder, stock, confirm=YES, report=QUIET)
    assert b.rescue_selector(device, folder, stock, confirm=YES, report=QUIET)
    assert b.restore(device, folder, stock, confirm=YES, report=QUIET)
    assert device.data == stock


def test_restore_refuses_data_this_host_did_not_write(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    device.data[b.SLOT1_APP + 4] = 0x00  # clears bits the candidate has set
    changes = len(device.changes)
    with pytest.raises(ValueError, match="not erasing"):
        b.restore(device, folder, stock, confirm=YES, report=QUIET)
    assert len(device.changes) == changes


def test_restore_leaves_the_private_store_unless_production_ran(stock, tmp_path):
    image = make_image(trial=True)
    device, folder = staged(stock, tmp_path, image)
    device.data[b.STORE] = 0
    lines = []
    assert b.restore(device, folder, stock, confirm=YES, report=lines.append)
    assert device.data[b.STORE] == 0
    assert any("left as is" in line for line in lines)
    assert b.STORE not in device.changes


def test_live_data_in_reserved_store_blocks_production_before_selector(stock, tmp_path):
    image = make_image()
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    before = len(device.changes)
    device.data[b.STORE + 10] = 0
    with pytest.raises(ValueError, match="Reserved production store"):
        b.activate(
            device, folder, stock, image, sha(image), recovery="catch",
            production_from_stock=True, confirm=YES, report=QUIET,
        )  # fmt: skip
    assert len(device.changes) == before
    assert not b.load_state(folder, stock)["production"]


def test_restore_clears_the_private_store_after_production(stock, tmp_path):
    image = make_image()
    device, folder = staged(stock, tmp_path, image)
    prove(device, folder, stock)
    assert b.activate(
        device, folder, stock, image, sha(image), recovery="catch",
        production_from_stock=True, confirm=YES, report=QUIET,
    )  # fmt: skip
    device.data[b.STORE + 3 * b.SEC] = 0  # production wrote its settings
    assert b.rescue_selector(device, folder, stock, confirm=YES, report=QUIET)
    assert b.restore(device, folder, stock, confirm=YES, report=QUIET)
    assert device.data == stock
    assert not b.load_state(folder, stock)["production"]


@pytest.mark.parametrize("effect", ["none", "partial", "full"])
def test_interrupted_restore_resumes(stock, tmp_path, effect):
    image = make_image(trial=True)
    chain = b._chain(image)
    base, base_folder = staged(stock, tmp_path, image)
    trial_boots(base)
    selector = bytes(base.data[b.OTA_ADDR : b.SLOT1_APP])
    probe = Nor(base.data)
    folder = tmp_path / "probe"
    shutil.copytree(base_folder, folder)
    assert b.restore(probe, folder, stock, confirm=YES, report=QUIET)
    for k in range(1, probe.ops + 1):
        device = Nor(base.data, fail_at=k, effect=effect)
        folder = tmp_path / f"run{k}"
        shutil.copytree(base_folder, folder)
        with pytest.raises((OSError, ValueError)):
            b.restore(device, folder, stock, confirm=YES, report=QUIET)
        assert device.late_writes == 0
        outside_slot1_unchanged(device, stock, selector)
        never_partly_loadable(device, chain)
        device.reconnect()
        assert b.restore(device, folder, stock, confirm=YES, report=QUIET)
        assert device.data[b.SLOT1_APP : b.SYSINFO_ADDR] == stock[b.SLOT1_APP : b.SYSINFO_ADDR]


# ── Entering BROM ────────────────────────────────────────────────────────────

BROM_ACK = bytes.fromhex("42524f4d06021e4200000004")


class Port:
    """A CH340 port: a Hokku image with a rescue hatch, then the BROM."""

    def __init__(self, *, ack_after: int | None = 2, brom=True, console=b""):
        self.rx = bytearray()
        self.tx = bytearray()
        self.magics = 0
        self.ack_after = ack_after
        self.brom = brom
        self.in_brom = False
        self.console = console
        self.is_open = True
        self.timeout = 0
        self.port, self.baudrate = "fake", 115200

    def write(self, data):
        self.tx += data
        if self.in_brom:
            if data == bytes([0x55]):
                self.rx += b"OK"
            elif data == frame_getflashid():
                self.rx += BROM_ACK + b"\x0b\x40\x17\x00"
        elif data == b.RESCUE_MAGIC:
            self.magics += 1
            if self.ack_after is not None and self.magics == self.ack_after:
                self.rx += b"\r\n" + b.RESCUE_BANNER + b"\r\n\r\n" + b.RESCUE_ACK + b"\r\n"
                self.in_brom = self.brom
        elif data == b"\nstatus\n":
            self.rx += self.console
        elif data == b"upgrade\n":
            self.in_brom = self.brom
        return len(data)

    def read(self, n=1):
        out = bytes(self.rx[:n])
        del self.rx[:n]
        return out

    def flush(self):
        pass

    def reset_input_buffer(self):
        self.rx.clear()

    def close(self):
        self.is_open = False


class Clock:
    def __init__(self, step=0.01):
        self.now, self.step = 0.0, step

    def __call__(self):
        self.now += self.step
        return self.now


def test_rescue_catch_survives_reenumeration_then_verifies_ack_and_brom():
    port = Port(ack_after=3)
    events = iter([OSError, OSError, port])

    def open_port():
        item = next(events, port)
        if item is OSError:
            raise OSError("absent")
        return cast(Serial, item)

    lines = []
    device = b.catch_rescue(open_port, report=lines.append, clock=Clock(), sleep=lambda _: None)
    assert device.ser is port and port.is_open
    assert port.tx.count(b.RESCUE_MAGIC) == 3
    assert any("acknowledged" in line for line in lines)
    assert lines[-1].startswith("BROM handshake OK")


def test_rescue_catch_reopens_a_port_that_vanishes_mid_stream():
    first, second = Port(ack_after=None), Port(ack_after=1)
    opened = []

    def read_then_vanish(n=1):
        raise OSError("device disconnected")

    first.read = read_then_vanish

    def open_port():
        port = second if opened else first
        opened.append(port)
        return cast(Serial, port)

    lines = []
    device = b.catch_rescue(open_port, report=lines.append, clock=Clock(), sleep=lambda _: None)
    assert device.ser is second and not first.is_open
    assert "Port lost; waiting for it to return" in lines


def test_rescue_catch_without_ack_never_syncs_and_times_out():
    port = Port(ack_after=None)
    with pytest.raises(OSError, match="No rescue acknowledgement"):
        b.catch_rescue(
            lambda: cast(Serial, port),
            timeout=5,
            report=QUIET,
            clock=Clock(0.5),
            sleep=lambda _: None,
        )
    assert bytes([0x55]) not in port.tx and not port.is_open


def test_rescue_ack_without_brom_is_reported():
    port = Port(ack_after=1, brom=False)
    with pytest.raises(OSError, match="BROM never answered"):
        b.catch_rescue(
            lambda: cast(Serial, port),
            timeout=2,
            report=QUIET,
            clock=Clock(1.0),
            sleep=lambda _: None,
        )


def test_mask_rom_catch_requires_a_fresh_stock_start(monkeypatch):
    port = Port()
    port.in_brom = True
    monkeypatch.setattr(b, "identify_stock", lambda ser: None)
    device, proven = b.catch_brom(lambda: cast(Serial, port), report=QUIET)
    assert device.ser is port and not proven


@pytest.mark.parametrize("absent", [False, True])
def test_mask_rom_catch_counts_only_after_observed_disappearance(stock, tmp_path, absent):
    device, folder = Nor(stock), pair(tmp_path, stock)
    caught, proven = catch_session(device, absent)
    assert caught is device and proven is absent
    if not absent:
        with pytest.raises(ValueError, match="No fresh"):
            b.record_entry(device, folder, stock, "catch", report=QUIET)
        assert not (folder / b.STATE_NAME).exists()


def test_production_console_upgrade_requires_a_ready_line():
    identity = b"status: fw=1.2.6 model=bigme-f13 image=HOKKU_TARGET:bigme_f13; HOKKU_TRIAL:0;\r\n"
    for state in (b"", b"status: upgrade=busy\r\n", b"status: upgrade=ready-ish\r\n"):
        port = Port(console=identity + state + b"status: slot=1 confirm=yes\r\n")
        with pytest.raises(ValueError, match="readiness"):
            b.enter_from_hokku(port, report=QUIET, sleep=lambda _: None)
        assert b"upgrade\n" not in port.tx
    port = Port(console=identity + b"status: upgrade=ready\r\nstatus: slot=1 confirm=yes\r\n")
    assert b.enter_from_hokku(port, report=QUIET, sleep=lambda _: None).ser is port


def test_hokku_entry_identifies_the_f13_image_before_upgrade():
    status = (
        b"OK\r\nstatus: fw=1.2.2 model=bigme-f13 image=HOKKU_TARGET:bigme_f13; HOKKU_TRIAL:1;\r\n"
        b"status: slot=1 rollback_armed=1 confirm=trial\r\n"
    )
    port = Port(console=status)
    lines = []
    assert b.enter_from_hokku(port, report=lines.append, sleep=lambda _: None).ser is port
    assert lines == ["Hokku F13 1.2.2 (trial)"]
    other = Port(console=status.replace(b"bigme_f13", b"bigme_f7"))
    with pytest.raises(ValueError):
        b.enter_from_hokku(other, report=QUIET, sleep=lambda _: None)
    assert b"upgrade" not in other.tx


# ── tools/f13_setup.py ───────────────────────────────────────────────────────


@pytest.fixture
def cli(stock, tmp_path, monkeypatch):
    """Run f13_setup.main against one synthetic unit; returns (run, device)."""
    device = Nor(stock)
    image = make_image(trial=True)
    (tmp_path / "trial.img").write_bytes(image)
    folder = pair(tmp_path, stock)
    reenumerated = {"value": True}
    monkeypatch.setattr(device, "close", lambda: None, raising=False)

    def connect(port, entry, timeout):
        return catch_session(device, reenumerated["value"]) if entry == "catch" else (device, False)

    monkeypatch.setattr(f13_setup, "connect", connect)
    monkeypatch.setattr(f13_setup.sys.stdin, "isatty", lambda: True)

    def run(*args, answers=()):
        replies = iter(answers)
        monkeypatch.setattr("builtins.input", lambda _: next(replies))
        return f13_setup.main(["--backup", str(folder), "--port", "p", *args])

    run.__dict__.update(image=tmp_path / "trial.img", folder=folder, reenumerated=reenumerated)
    return run, device


def test_cli_requires_the_pinned_sha_for_stage_and_activate(cli):
    run, _ = cli
    for op in ("stage", "activate", "refresh-production", "adopt-ota"):
        with pytest.raises(SystemExit):
            run(op, "--image", str(run.image))
    with pytest.raises(SystemExit):
        run("status", "--write")


def test_cli_write_refused_without_a_terminal(cli, monkeypatch):
    run, _ = cli
    monkeypatch.setattr(f13_setup.sys.stdin, "isatty", lambda: False)
    with pytest.raises(SystemExit):
        run("rescue-selector", "--write")


def test_cli_dry_run_stage_writes_nothing(cli, capsys):
    run, device = cli
    image = run.image.read_bytes()
    assert run("stage", "--image", str(run.image), "--sha256", sha(image)) == 0
    assert not device.changes
    out = capsys.readouterr().out
    assert "Dry run" in out and f"{b.SLOT1_APP:#x}" in out


def test_cli_wrong_sha_stops_before_connecting(cli, monkeypatch, capsys):
    run, _ = cli
    monkeypatch.setattr(f13_setup, "connect", lambda *a: pytest.fail("connected"))
    assert run("stage", "--image", str(run.image), "--sha256", "0" * 64) == 1
    assert "SHA-256" in capsys.readouterr().err


def test_cli_catch_proof_then_stage_and_activate(cli, capsys):
    run, device = cli
    digest = sha(run.image.read_bytes())
    pinned = ("--image", str(run.image), "--sha256", digest)
    run.reenumerated["value"] = False
    assert run("status", "--entry", "catch") == 0
    assert "not recorded" in capsys.readouterr().out
    assert run("stage", *pinned, "--write", answers=["stage"]) == 1
    assert "Recovery not proven" in capsys.readouterr().err
    assert not device.changes
    run.reenumerated["value"] = True
    for _ in range(b.RECOVERY_PROOFS):
        assert run("status", "--entry", "catch") == 0
    assert run("stage", *pinned, "--write", answers=["stage"]) == 0
    assert run("activate", *pinned, "--write", answers=["recovery-proven", "nope"]) == 1
    assert device.data[b.OTA_ADDR : b.SLOT1_APP] != SLOT1_FACTORY
    assert run("activate", *pinned, "--write", answers=["recovery-proven", "activate-trial"]) == 0
    assert device.data[b.OTA_ADDR : b.SLOT1_APP] == SLOT1_FACTORY
    assert run("rescue-selector", "--write", answers=["rescue-selector"]) == 0
    assert run("restore", "--write", answers=["restore"]) == 0
    assert device.data == run.folder.joinpath("stock1.bin").read_bytes()


def test_cli_rehearses_full_promotion_and_activation_without_proof(stock, tmp_path, monkeypatch):
    d, folder = installed_guarded(stock, tmp_path)
    image = make_image(app_tail=b"production")
    path = tmp_path / "production.img"
    path.write_bytes(image)
    args = [
        "--backup",
        str(folder),
        "--port",
        "p",
        "--entry",
        "rescue",
        "--image",
        str(path),
        "--sha256",
        sha(image),
    ]
    monkeypatch.setattr(d, "close", lambda: None, raising=False)
    monkeypatch.setattr(f13_setup, "connect", lambda *args: (d, False))
    for op in ("promote", "activate"):
        state = b.load_state(folder, stock)
        state["recovery"] = []
        b._save_state(folder, state)
        before = {p: p.read_bytes() for p in folder.iterdir()}
        d.changes.clear()
        assert f13_setup.main([op, *args]) == 0
        for address in (b.MAX_IMAGE - 1, b.SLOT1_APP + 0x20000, b.STORE_END - 1):
            d.data[address] ^= 1
            assert f13_setup.main([op, *args]) == 1
            d.data[address] ^= 1
        assert not d.changes
        assert {p: p.read_bytes() for p in folder.iterdir()} == before
        if op == "promote":
            prove(d, folder, stock)
            assert transition_to(d, folder, stock, image, op)


def test_cli_refresh_needs_qualified_stock_and_adoption_is_explicit(stock, tmp_path, monkeypatch):
    d, folder, guarded, image, _ = promoted(stock, tmp_path, migrated=True)
    path = tmp_path / "update.img"
    new = make_image(app_tail=b"new release")
    path.write_bytes(new)
    args = ["--backup", str(folder), "--port", "p", "--image", str(path), "--sha256", sha(new)]
    monkeypatch.setattr(f13_setup.sys.stdin, "isatty", lambda: True)
    monkeypatch.setattr(d, "close", lambda: None, raising=False)
    monkeypatch.setattr(f13_setup, "connect", lambda *a: pytest.fail("connected"))
    for flags in ([], ["--fast"], ["--fast", "--entry", "rescue"]):
        assert f13_setup.main(["refresh-production", *args, "--write", *flags]) == 1
    assert production(d, folder, stock, image)
    install_ota_slot(d, 0, new)
    runtime(d, 0)
    d.data[b.OTA_ADDR : b.SLOT1_APP] = stock[b.OTA_ADDR : b.SLOT1_APP]
    d.changes.clear()
    monkeypatch.setattr(f13_setup, "connect", lambda *a: (d, False))
    journal = (folder / b.STATE_NAME).read_bytes()
    messages = []
    assert b.status(d, folder, stock, report=messages.append) == "factory"
    assert any("adopt-ota" in message for message in messages)
    command = ["adopt-ota", *args, "--entry", "rescue"]
    assert f13_setup.main(command) == 0
    assert (folder / b.STATE_NAME).read_bytes() == journal
    answers = iter(["recovery-proven", "cancel", "recovery-proven", "adopt-ota"])
    monkeypatch.setattr("builtins.input", lambda _: next(answers))
    assert f13_setup.main([*command, "--write"]) == 1
    assert (folder / b.STATE_NAME).read_bytes() == journal
    assert f13_setup.main([*command, "--write"]) == 0
    assert b.load_state(folder, stock)["paired"]
    assert not (folder / b.GUARDED_STORE).exists()
    with pytest.raises(ValueError, match="No matching"):
        demote(d, folder, stock, guarded)
    assert not d.changes


def test_cli_inspect_is_offline(cli, monkeypatch, capsys):
    run, _ = cli
    monkeypatch.setattr(f13_setup, "connect", lambda *a: pytest.fail("connected"))
    image = run.image.read_bytes()
    argv = [
        "inspect",
        "--backup",
        str(run.folder),
        "--image",
        str(run.image),
        "--sha256",
        sha(image),
    ]
    assert f13_setup.main(argv) == 0
    out = capsys.readouterr().out
    assert "trial build" in out and "matches --sha256" in out
