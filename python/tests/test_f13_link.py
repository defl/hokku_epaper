"""A working USB bridge is not evidence of a reliable whole-session link."""

from __future__ import annotations

import hashlib
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from hokku.common.xr872 import flasher
from hokku.screens.bigme_f13 import bootstrap as b
from hokku.screens.bigme_f13 import link
from tests.test_f13_bootstrap import f13_setup, installed_guarded, make_image


@pytest.fixture
def bench(tmp_path, monkeypatch):
    monkeypatch.setattr(b, "LOADER_SHA256", hashlib.sha256(b"loader").hexdigest())
    stock = make_image(factory=True)
    d, folder = installed_guarded(stock, tmp_path)
    guarded = (folder / b.STAGED_NAME).read_bytes()
    path = tmp_path / "production.img"
    path.write_bytes(make_image(app_tail=b"production"))
    clock = SimpleNamespace(now=100.0)
    timer = SimpleNamespace(monotonic=lambda: clock.now)
    monkeypatch.setattr(flasher, "time", timer)
    monkeypatch.setattr(f13_setup, "time", timer)
    d.ser = Mock(baudrate=115200)
    monkeypatch.setattr(d, "close", lambda: None)
    monkeypatch.setattr(d, "change_baud", lambda rate: setattr(d.ser, "baudrate", rate) or True)
    monkeypatch.setattr(d, "sync", lambda **kw: True)
    monkeypatch.setattr(f13_setup.sys.stdin, "isatty", lambda: True)
    connections = []

    def connect(port, entry, timeout):
        connections.append((port, entry))
        d.ser.baudrate = 115200
        return d, False

    monkeypatch.setattr(f13_setup, "connect", connect)

    def run(op, *, fast=True, port="unit", delay=0, write=False, image=path, entry="stock"):
        def answer(prompt):
            clock.now += delay
            return prompt.split()[1]

        monkeypatch.setattr("builtins.input", answer)
        args = [op, "--backup", str(folder), "--port", port, "--entry", entry]
        if op != "link-check":
            args.extend(
                ["--image", str(image), "--sha256", hashlib.sha256(image.read_bytes()).hexdigest()]
            )
        if fast:
            args.append("--fast")
        if write:
            args.extend(["--write", "--budget", "180"])
            if op == "activate":
                args.append("--production-from-stock")
        return f13_setup.main(args)

    return SimpleNamespace(
        device=d, run=run, calls=connections, folder=folder, guarded=guarded, clock=clock
    )


def test_fresh_fast_link_checks_are_required_before_even_leaving_guarded_service(bench):
    for op in ("promote", "demote", "activate"):
        assert bench.run(op, write=True, fast=False) == 1
        assert bench.run(op, write=True) == 1
    assert not bench.calls
    assert bench.run("link-check") == 0
    assert bench.run("promote", write=True) == 1
    assert len(bench.calls) == 1
    assert bench.run("link-check") == 0
    assert bench.run("promote", write=True, port="another") == 1
    assert bench.run("promote", write=True, entry="brom") == 1
    assert not bench.device.changes and len(bench.calls) == 2
    settings = bytes(bench.device.data[b.STORE : b.STORE_END])
    assert bench.run("promote", write=True) == 0
    assert b._selector(bench.device.data[b.OTA_ADDR : b.SLOT1_APP]) == 0
    prior = bench.folder / "original.img"
    prior.write_bytes(bench.guarded)
    assert bench.run("demote", image=prior, write=True) == 0
    assert bench.device.data[b.SLOT1_APP : b.SLOT1_APP + len(b._chain(bench.guarded))] == b._chain(
        bench.guarded
    )
    assert bench.device.data[b.STORE : b.STORE_END] == settings
    assert bench.run("activate", image=prior, write=True) == 0
    assert b._selector(bench.device.data[b.OTA_ADDR : b.SLOT1_APP]) == 1


def test_expired_qualification_cannot_start_promotion(bench, monkeypatch):
    assert bench.run("link-check") == bench.run("link-check") == 0
    now = link.time.time()
    monkeypatch.setattr(link, "time", SimpleNamespace(time=lambda: now + link.MAX_AGE))
    assert bench.run("promote", write=True) == 1
    assert len(bench.calls) == 2 and not bench.device.changes


def test_fast_evidence_cannot_stand_in_for_recovery(bench):
    assert bench.run("link-check") == bench.run("link-check") == 0
    stock = b.load_backup(bench.folder)
    state = b.load_state(bench.folder, stock)
    state["recovery"] = []
    b._save_state(bench.folder, state)
    assert bench.run("promote", write=True) == 1
    assert len(bench.calls) == 2 and not bench.device.changes


def test_changed_vendor_data_blocks_promotion(bench):
    assert bench.run("link-check") == bench.run("link-check") == 0
    bench.device.data[b.SYSINFO_ADDR + 0x23456] ^= 1
    assert bench.run("promote", write=True) == 1
    assert not bench.device.changes


def test_unstable_fast_read_revokes_evidence(bench, monkeypatch):
    assert bench.run("link-check") == bench.run("link-check") == 0
    orig = bench.device.read_sector
    seen = 0

    def read(addr, size):
        nonlocal seen
        buf = orig(addr, size)
        if addr == 0:
            seen += 1
            if seen == 2:
                return buf[:-1]
        return buf

    monkeypatch.setattr(bench.device, "read_sector", read)
    assert bench.run("link-check") == 1
    assert bench.run("promote", write=True) == 1
    assert len(bench.calls) == 3 and not bench.device.changes


def test_operator_delay_does_not_buy_more_time_to_erase(bench):
    assert bench.run("link-check") == bench.run("link-check") == 0
    assert bench.run("promote", write=True, delay=link.SESSION_SECONDS - 1) == 1
    assert not bench.device.changes


def test_time_to_finish_is_reserved_before_invalidating_the_header(bench, monkeypatch):
    assert bench.run("link-check") == bench.run("link-check") == 0
    orig = bench.device.read_sector

    def slow(addr, size):
        if addr == b.SLOT1_APP and size == b.READ_BLOCK:
            bench.clock.now += link.SESSION_SECONDS - 16
        return orig(addr, size)

    monkeypatch.setattr(bench.device, "read_sector", slow)
    assert bench.run("promote", write=True) == 1
    assert not bench.device.changes


def test_cannot_reuse_a_rom_session_for_link_evidence(bench):
    for entry in ("rescue", "brom", "hokku", "catch"):
        with pytest.raises(SystemExit):
            bench.run("link-check", entry=entry)
    assert not bench.calls


def test_timed_link_reserves_transaction_before_erase_and_rejects_short_tx(monkeypatch):
    port = Mock(port="usb", baudrate=flasher.FAST_BAUD)
    unit = flasher.XR872Flasher(ser=port)
    monkeypatch.setattr(flasher.time, "monotonic", lambda: 100.0)
    unit.deadline = 101.0
    with pytest.raises(TimeoutError):
        unit.erase_flash(b.SLOT1_APP, flasher.ERASE_TYPE_4K)
    with pytest.raises(TimeoutError):
        unit.write_sector(b.SLOT1_APP, bytes(512))
    port.write.assert_not_called()
    unit.deadline = 250.0
    port.write.return_value = 1
    with pytest.raises(OSError, match="Short serial write"):
        unit.get_flash_jedec()
    port.read.assert_not_called()
    port.flush.assert_not_called()
