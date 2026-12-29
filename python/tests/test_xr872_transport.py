"""Lost replies must not turn into successful flash writes."""

from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from hokku.common.xr872.flasher import XR872Flasher, cmd_erase, cmd_write

ACK = b"BROM\x06\x00\x00\x00\x00\x00\x00\x00"


@pytest.mark.parametrize("length", [0, 4, 5, 11, 12])
def test_write_requires_complete_final_response(monkeypatch, length):
    port = Mock(port="test", baudrate=115200)
    device = XR872Flasher(ser=port)
    monkeypatch.setattr(device, "_send_cmd", lambda _: ACK)
    monkeypatch.setattr(device, "_read_exact", lambda *a, **kw: ACK[:length])
    assert device.write_sector(0x181000, bytes(512)) is (length == len(ACK))


@pytest.mark.parametrize("command", [cmd_erase, cmd_write])
def test_raw_f7_cli_refuses_f13_before_first_destructive_command(command, tmp_path, monkeypatch):
    source = tmp_path / "image.bin"
    source.write_bytes(bytes(512))
    args = SimpleNamespace(port="test", verbose=False, addr="0x8000", input=source)
    port = Mock(port="test", baudrate=115200)
    monkeypatch.setattr("hokku.common.xr872.flasher.serial.Serial", lambda *a, **kw: port)
    monkeypatch.setattr(XR872Flasher, "sync", lambda self: True)
    monkeypatch.setattr(XR872Flasher, "get_flash_jedec", lambda self: b"\x0b\x40\x17")
    monkeypatch.setattr("hokku.common.xr872.flasher._enter_brom", lambda args: None)
    assert command(args) == 1
    port.write.assert_not_called()
