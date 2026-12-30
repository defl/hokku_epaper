"""Flash / OTA tests common to all screens (model-agnostic or cross-model).

This is the "stuff for all screens" tier, mirroring the firmware's ``common/all``
suite. It covers the parts of the flash + OTA feature that are not specific to one
ESP32 board: the background :class:`FlashJobManager` (incl. its model dispatch),
the model-aware ``/hokku/firmware.bin`` serving + per-model version reporting, the
``/flash/devices`` scan classification, the ServeScheduler OTA pending/error
bookkeeping, and the generic ``serve_binary`` OTA-update signalling.

Per-board ESP32 flash internals live in ``test_flash_esp32.py`` (run against both
ESP32 screens); the Bigme F7 bootstrap lives in ``test_flash_f7.py``.

Hardware-free: esptool/serial are never invoked.
"""

from __future__ import annotations

import hashlib
import json
import threading
import time
from dataclasses import replace
from pathlib import Path

import pytest

from hokku.screens import bigme_f7, huessen_epf1301, seeedstudio_e1004
from hokku.screens.bigme_f7 import firmware as bigme_f7_firmware
from hokku.screens.bigme_f13 import bootstrap as f13_bootstrap
from hokku.screens.bigme_f13 import firmware as bigme_f13_firmware
from hokku.screens.huessen_epf1301.constants import APP_OFFSET
from hokku.webserver import flashing
from hokku.webserver import flask_app as flask_app_mod
from hokku.webserver.app_config import AppConfig
from hokku.webserver.app_state import AppState, build_manager
from hokku.webserver.firmware_library import FirmwareStore
from hokku.webserver.flask_app import OTA_MAX_ATTEMPTS, create_app
from hokku.webserver.image_classifier import ImageClassifier
from hokku.webserver.image_manager_single import SingleThreadedImageManager
from hokku.webserver.serve_scheduler import ServeScheduler

# ── helpers ───────────────────────────────────────────────────────────────────


def _make_app_header(version: bytes = b"9.9.9") -> bytes:
    """A 256-byte app header with the version string at bytes 48:80."""
    header = bytearray(256)
    header[0:12] = b"hokku_epaper"
    header[48 : 48 + len(version)] = version
    return bytes(header)


def _sched(app_config: AppConfig) -> tuple[SingleThreadedImageManager, ServeScheduler]:
    mgr = SingleThreadedImageManager(app_config)
    mgr.sync()
    return mgr, ServeScheduler(mgr)


def _bare_state(app_config: AppConfig) -> AppState:
    clf = ImageClassifier(app_config)
    mgr = build_manager(app_config, clf)
    return AppState(app_config, clf, mgr, ServeScheduler(mgr))


def _state_with_image(app_config: AppConfig, make_test_image) -> AppState:
    clf = ImageClassifier(app_config)
    mgr = build_manager(app_config, clf)
    make_test_image(Path(app_config.upload_dir) / "a.png")
    mgr.sync()
    mgr.wait_for_idle()
    return AppState(app_config, clf, mgr, ServeScheduler(mgr))


def _client(state: AppState, tmp_path: Path):
    app = create_app(state, config_path=tmp_path / "cfg.json", template_folder=None)
    app.config["TESTING"] = True
    return app.test_client()


def _wait_until(pred, timeout=5.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if pred():
            return
        time.sleep(0.02)
    raise AssertionError("condition not met within timeout")


# ── FlashJobManager ─────────────────────────────────────────────────────────


def test_job_manager_no_job_status_none():
    mgr = flashing.FlashJobManager()
    assert mgr.status() is None
    assert mgr.is_busy() is False


def test_job_manager_runs_and_streams(monkeypatch):
    def fake_flash(port, config, firmware_path, on_line):
        on_line("line one")
        on_line("line two")
        return {"config_version_ok": True}

    monkeypatch.setattr(huessen_epf1301, "flash_device", fake_flash)
    mgr = flashing.FlashJobManager()
    fw = Path("fw.bin")
    job_id = mgr.start("COM9", {"wifi_ssid1": "x", "image_url": "y"}, fw)
    assert job_id is not None
    _wait_until(lambda: (mgr.status() or {}).get("state") != "running")
    st = mgr.status()
    assert st is not None
    assert st["state"] == "done"
    assert st["log"] == ["line one", "line two"]
    assert st["result"] == {"config_version_ok": True}
    assert st["finished_at"] is not None


class _FakeScreen:
    """Minimal stand-in exposing just the boot_app the deferred boot calls."""

    def __init__(self):
        self.booted: list[str] = []

    def boot_app(self, port):
        self.booted.append(port)
        return True


def test_deferred_boot_restarts_a_screen_a_scan_left_in_the_bootloader():
    """A scan holds the screen in the bootloader so the flash that usually follows
    cannot interrupt a panel repaint. If no flash comes, it must still recover."""
    mgr = flashing.FlashJobManager()
    screen = _FakeScreen()
    mgr.arm_deferred_boot(screen, ["COM9"], delay=0.05)
    _wait_until(lambda: screen.booted == ["COM9"])
    assert screen.booted == ["COM9"]


def test_starting_a_flash_cancels_the_deferred_boot(monkeypatch):
    """The flash is what the hold was for, and it boots the screen itself."""

    def fake_flash(port, config, firmware_path, on_line):
        return {"config_version_ok": True}

    monkeypatch.setattr(huessen_epf1301, "flash_device", fake_flash)
    mgr = flashing.FlashJobManager()
    screen = _FakeScreen()
    mgr.arm_deferred_boot(screen, ["COM9"], delay=0.2)
    assert mgr.start("COM9", {}, Path("fw.bin")) is not None
    _wait_until(lambda: (mgr.status() or {}).get("state") != "running")
    time.sleep(0.4)  # past when the timer would have fired
    assert screen.booted == [], "the flash owns the boot; the timer must not fire"


def test_job_manager_dispatches_by_model(monkeypatch):
    """start(screen_model=...) routes to that screen's flash_device (its spec)."""
    calls: list[str] = []

    def make_fake(name):
        def fake_flash(port, config, firmware_path, on_line):
            calls.append(name)
            on_line(f"flashing {name}")
            return {"config_version_ok": True}

        return fake_flash

    monkeypatch.setattr(huessen_epf1301, "flash_device", make_fake("huessen"))
    monkeypatch.setattr(seeedstudio_e1004, "flash_device", make_fake("seeed"))
    mgr = flashing.FlashJobManager()
    mgr.start("COM9", {}, Path("fw.bin"), screen_model="seeedstudio_e1004")
    _wait_until(lambda: (mgr.status() or {}).get("state") != "running")
    st = mgr.status()
    assert st is not None
    assert st["state"] == "done"
    assert st["screen_model"] == "seeedstudio_e1004"
    assert calls == ["seeed"]


def test_job_manager_unknown_model_errors(monkeypatch):
    mgr = flashing.FlashJobManager()
    mgr.start("COM9", {}, Path("fw.bin"), screen_model="nonesuch")
    _wait_until(lambda: (mgr.status() or {}).get("state") != "running")
    st = mgr.status()
    assert st is not None
    assert st["state"] == "error"
    assert "nonesuch" in st["error"]


def test_job_manager_rejects_concurrent(monkeypatch):
    release = threading.Event()

    def slow_flash(port, config, firmware_path, on_line):
        on_line("working")
        release.wait(timeout=5)

    monkeypatch.setattr(huessen_epf1301, "flash_device", slow_flash)
    mgr = flashing.FlashJobManager()
    fw = Path("fw.bin")
    first = mgr.start("COM9", {}, fw)
    _wait_until(lambda: mgr.is_busy())
    second = mgr.start("COM9", {}, fw)
    assert first is not None
    assert second is None  # busy
    release.set()
    _wait_until(lambda: not mgr.is_busy())


def test_job_manager_records_error(monkeypatch):
    def boom(port, config, firmware_path, on_line):
        raise huessen_epf1301.EsptoolError("esptool exited 2")

    monkeypatch.setattr(huessen_epf1301, "flash_device", boom)
    mgr = flashing.FlashJobManager()
    mgr.start("COM9", {}, Path("fw.bin"))
    _wait_until(lambda: (mgr.status() or {}).get("state") != "running")
    st = mgr.status()
    assert st is not None
    assert st["state"] == "error"
    assert "esptool exited 2" in st["error"]
    assert any("ERROR" in line for line in st["log"])


def _slow_flash(release):
    def slow(port, config, firmware_path, on_line):
        on_line("working")
        release.wait(timeout=5)

    return slow


def test_scan_holds_the_single_slot():
    mgr = flashing.FlashJobManager()
    assert mgr.begin_scan() is True
    assert mgr.is_busy() is True
    # A flash cannot start while a scan holds the serial slot (the TOCTOU fix).
    assert mgr.start("COM9", {}, Path("fw.bin")) is None
    # Nor can a second scan reserve it.
    assert mgr.begin_scan() is False
    mgr.end_scan()
    assert mgr.is_busy() is False
    # Slot is free again for a flash.
    assert mgr.begin_scan() is True
    mgr.end_scan()


def test_flash_blocks_scan(monkeypatch):
    release = threading.Event()
    monkeypatch.setattr(huessen_epf1301, "flash_device", _slow_flash(release))
    mgr = flashing.FlashJobManager()
    mgr.start("COM9", {}, Path("fw.bin"))
    _wait_until(lambda: mgr.is_busy())
    assert mgr.begin_scan() is False  # scan refused while a flash runs
    release.set()
    _wait_until(lambda: not mgr.is_busy())


def test_cancel_refuses_esp32_flash(monkeypatch):
    # esptool is not interruptible, so cancel() must NOT falsely report success.
    release = threading.Event()
    monkeypatch.setattr(huessen_epf1301, "flash_device", _slow_flash(release))
    mgr = flashing.FlashJobManager()
    mgr.start("COM9", {}, Path("fw.bin"))
    _wait_until(lambda: mgr.is_busy())
    assert mgr.cancel() is False
    release.set()
    _wait_until(lambda: not mgr.is_busy())


def test_thread_start_failure_frees_slot(monkeypatch):
    # If the OS refuses a new thread, the job must not wedge the slot in "running".
    def boom(self):
        raise RuntimeError("can't start new thread")

    monkeypatch.setattr(threading.Thread, "start", boom)
    mgr = flashing.FlashJobManager()
    job_id = mgr.start("COM9", {}, Path("fw.bin"))
    assert job_id is not None
    st = mgr.status()
    assert st is not None
    assert st["state"] == "error"
    assert "could not start" in st["error"]
    assert mgr.is_busy() is False  # slot freed, next flash can proceed


# ── Flask flash routes ────────────────────────────────────────────────────────


@pytest.fixture
def flash_client(app_config):
    clf = ImageClassifier(app_config)
    mgr = build_manager(app_config, clf)
    state = AppState(app_config, clf, mgr, ServeScheduler(mgr))
    app = create_app(state)
    app.config["TESTING"] = True
    return app.test_client()


@pytest.mark.parametrize("address", [None, "127.0.0.1", "127.0.1.1", "0.0.0.0"])  # noqa: S104 - invalid suggestion, not a bind
def test_server_url_does_not_suggest_an_unreachable_host(flash_client, monkeypatch, address):
    # The default hostname is configured but no mDNS advert was registered.
    monkeypatch.setattr(flask_app_mod, "_get_local_ip", lambda: address)
    result = flash_client.get("/hokku/api/flash/server_url").get_json()
    assert result["url"] is None and result["address"] is None and result["via"] is None


def test_server_url_uses_local_ip(app_config, monkeypatch):
    # Force IP path: no mDNS configured, so endpoint falls back to local IP.
    cfg = replace(app_config, mdns_hostname="")
    clf = ImageClassifier(cfg)
    mgr = build_manager(cfg, clf)
    state = AppState(cfg, clf, mgr, ServeScheduler(mgr))
    app = create_app(state)
    app.config["TESTING"] = True
    client = app.test_client()

    monkeypatch.setattr("hokku.webserver.flask_app._get_local_ip", lambda: "10.1.2.3")
    r = client.get("/hokku/api/flash/server_url")
    assert r.status_code == 200
    j = r.get_json()
    assert j["address"] == "10.1.2.3"
    assert j["url"] == f"http://10.1.2.3:{j['port']}/hokku/screen/"


def test_flash_start_requires_fields(flash_client):
    r = flash_client.post("/hokku/api/flash/start", json={})
    # 400 when firmware + NVS tool are available; 503 if either is missing.
    # Either way the flash is not started.
    assert r.status_code in (400, 503)


def test_flash_start_unknown_model_400(flash_client):
    # An unrecognised ESP32 model is rejected up front, regardless of firmware.
    r = flash_client.post(
        "/hokku/api/flash/start",
        json={"screen_model": "nonesuch", "port": "COM9", "wifi_ssid1": "x", "image_url": "y"},
    )
    assert r.status_code == 400
    assert "nonesuch" in r.get_json()["error"]


def test_flash_status_starts_idle(flash_client):
    r = flash_client.get("/hokku/api/flash/status")
    assert r.status_code == 200
    assert r.get_json()["state"] == "idle"


def test_flash_start_dispatches_selected_model_end_to_end(app_config, tmp_path, monkeypatch):
    """A POST with screen_model=seeedstudio_e1004 must flash with SEEED's firmware
    file and model — the operator's selector actually drives a seeed flash, not
    huessen's spec. This is the headline model-aware-dispatch path end to end."""
    seeed_fw = tmp_path / "hokku-seeedstudio_e1004-1.2.0.bin"
    seeed_fw.write_bytes(b"\x00" * (APP_OFFSET + 256))
    monkeypatch.setattr(seeedstudio_e1004, "merged_firmware_file", lambda *a, **k: seeed_fw)
    monkeypatch.setattr(seeedstudio_e1004, "nvs_tool_available", lambda: True)
    state = _bare_state(app_config)

    captured: dict = {}

    def fake_start(port, config, firmware_path, screen_model="huessen_epf1301"):
        captured.update(
            port=port, firmware_path=firmware_path, screen_model=screen_model, config=config
        )
        return 42

    monkeypatch.setattr(state.flash_jobs, "start", fake_start)
    client = _client(state, tmp_path)
    r = client.post(
        "/hokku/api/flash/start",
        json={
            "screen_model": "seeedstudio_e1004",
            "port": "COM9",
            "wifi_ssid1": "Net",
            "image_url": "http://x/hokku/screen/",
            "screen_name": "Den",
        },
    )
    assert r.status_code == 200
    assert r.get_json()["job_id"] == 42
    assert captured["screen_model"] == "seeedstudio_e1004"
    assert captured["firmware_path"] == seeed_fw  # seeed's bin, not huessen's
    assert captured["port"] == "COM9"


def test_flash_start_writes_the_pinned_firmware(app_config, tmp_path, monkeypatch):
    """A USB flash installs the firmware library's pinned version — the same one
    OTA serves — not the newest bundled build."""
    bundled_fw = tmp_path / "hokku-seeedstudio_e1004-1.2.6.bin"
    bundled_fw.write_bytes(b"\x00" * (APP_OFFSET + 256))
    monkeypatch.setattr(seeedstudio_e1004, "merged_firmware_file", lambda *a, **k: bundled_fw)
    monkeypatch.setattr(seeedstudio_e1004, "nvs_tool_available", lambda: True)
    fw_dir = tmp_path / "fw"
    fw_dir.mkdir()
    pinned_fw = fw_dir / "hokku-seeedstudio_e1004-1.2.4.bin"
    pinned_fw.write_bytes(b"\x00" * (APP_OFFSET + 256))
    FirmwareStore(fw_dir).set_pin("seeedstudio_e1004", "1.2.4")
    state = _bare_state(replace(app_config, firmware_dir=str(fw_dir)))

    captured: dict = {}
    monkeypatch.setattr(
        state.flash_jobs,
        "start",
        lambda port, config, firmware_path, screen_model="": captured.update(fw=firmware_path) or 1,
    )
    r = _client(state, tmp_path).post(
        "/hokku/api/flash/start",
        json={
            "screen_model": "seeedstudio_e1004",
            "port": "COM9",
            "wifi_ssid1": "Net",
            "image_url": "http://x/hokku/screen/",
        },
    )
    assert r.status_code == 200
    assert captured["fw"] == pinned_fw


def test_flash_start_remembers_wifi_credentials(app_config, tmp_path, monkeypatch):
    """Flashing persists the Wi-Fi credentials to config so the form pre-fills
    next time — the same network provisions every screen."""
    fw = tmp_path / "hokku-huessen_epf1301-1.2.9.bin"
    fw.write_bytes(b"\x00" * (APP_OFFSET + 256))
    monkeypatch.setattr(huessen_epf1301, "merged_firmware_file", lambda *a, **k: fw)
    monkeypatch.setattr(huessen_epf1301, "nvs_tool_available", lambda: True)
    state = _bare_state(app_config)
    monkeypatch.setattr(state.flash_jobs, "start", lambda *a, **k: 7)
    client = _client(state, tmp_path)

    r = client.post(
        "/hokku/api/flash/start",
        json={
            "port": "COM9",
            "wifi_ssid1": "Net",
            "wifi_pass1": "secret",
            "wifi_ssid2": "Net2",
            "wifi_pass2": "secret2",
            "image_url": "http://x/hokku/screen/",
        },
    )
    assert r.status_code == 200
    assert state.config.flash_wifi_ssid == "Net"
    assert state.config.flash_wifi_pass == "secret"  # noqa: S105
    assert state.config.flash_wifi_ssid2 == "Net2"
    assert state.config.flash_wifi_pass2 == "secret2"
    saved = json.loads((tmp_path / "cfg.json").read_text())
    assert saved["flash_wifi_ssid"] == "Net"


def _flash_ready_client(app_config, tmp_path, monkeypatch):
    """A client where huessen firmware + NVS tool are present, so /flash/start
    reaches field validation instead of short-circuiting on 503."""
    fw = tmp_path / "hokku-huessen_epf1301-1.2.9.bin"
    fw.write_bytes(b"\x00" * (APP_OFFSET + 256))
    monkeypatch.setattr(huessen_epf1301, "merged_firmware_file", lambda *a, **k: fw)
    monkeypatch.setattr(huessen_epf1301, "nvs_tool_available", lambda: True)
    return _client(_bare_state(app_config), tmp_path)


def test_flash_start_rejects_oversized_field(app_config, tmp_path, monkeypatch):
    client = _flash_ready_client(app_config, tmp_path, monkeypatch)
    r = client.post(
        "/hokku/api/flash/start",
        json={"port": "COM9", "wifi_ssid1": "x" * 33, "image_url": "http://x/hokku/screen/"},
    )
    assert r.status_code == 400
    assert "wifi_ssid1" in r.get_json()["error"]


def test_flash_start_rejects_bad_wifi_order(app_config, tmp_path, monkeypatch):
    client = _flash_ready_client(app_config, tmp_path, monkeypatch)
    r = client.post(
        "/hokku/api/flash/start",
        json={
            "port": "COM9",
            "wifi_ssid1": "Net",
            "image_url": "http://x/hokku/screen/",
            "wifi_order": "not-an-int",
        },
    )
    assert r.status_code == 400  # clean 400, not a 500


def test_flash_devices_503_when_no_esp32_firmware(app_config, tmp_path, monkeypatch):
    monkeypatch.setattr(huessen_epf1301, "merged_firmware_file", lambda *a, **k: None)
    monkeypatch.setattr(seeedstudio_e1004, "merged_firmware_file", lambda *a, **k: None)
    client = _client(_bare_state(app_config), tmp_path)
    assert client.get("/hokku/api/flash/devices").status_code == 503


def test_flash_devices_allowed_when_only_seeed_has_firmware(app_config, tmp_path, monkeypatch):
    seeed_fw = tmp_path / "hokku-seeedstudio_e1004-1.2.0.bin"
    seeed_fw.write_bytes(b"\x00")
    monkeypatch.setattr(huessen_epf1301, "merged_firmware_file", lambda *a, **k: None)
    monkeypatch.setattr(seeedstudio_e1004, "merged_firmware_file", lambda *a, **k: seeed_fw)
    monkeypatch.setattr(huessen_epf1301, "scan_devices", lambda **k: [])
    client = _client(_bare_state(app_config), tmp_path)
    assert client.get("/hokku/api/flash/devices").status_code == 200


def test_firmware_config_refused_when_build_slots_exhausted(app_config, tmp_path):
    # Hold every NVS-build slot so the next /firmware-config gets a 503 instead of
    # spawning yet another generator subprocess (the DoS guard).
    slots = flask_app_mod._nvs_build_slots
    held = 0
    try:
        while slots.acquire(blocking=False):
            held += 1
        assert held == flask_app_mod.OTA_NVS_MAX_CONCURRENT_BUILDS
        client = _client(_bare_state(app_config), tmp_path)
        r = client.get(
            "/hokku/firmware-config",
            headers={
                "X-Screen-Name": "Den",
                "X-Config-State": json.dumps(
                    {"wifi_ssid1": "Net", "image_url": "http://x/hokku/screen/"}
                ),
            },
        )
        assert r.status_code == 503
    finally:
        for _ in range(held):
            slots.release()


# ── /hokku/firmware.bin (model-aware OTA image serving) ───────────────────────


def test_firmware_bin_served(app_config, tmp_path, monkeypatch):
    monkeypatch.setattr(huessen_epf1301, "release_app_image", lambda *a, **k: b"APPDATA")
    client = _client(_bare_state(app_config), tmp_path)
    r = client.get("/hokku/firmware.bin")
    assert r.status_code == 200
    assert r.data == b"APPDATA"
    assert r.headers["Content-Type"] == "application/octet-stream"


def test_firmware_bin_404_when_absent(app_config, tmp_path, monkeypatch):
    monkeypatch.setattr(huessen_epf1301, "release_app_image", lambda *a, **k: None)
    client = _client(_bare_state(app_config), tmp_path)
    assert client.get("/hokku/firmware.bin").status_code == 404


def test_firmware_bin_model_aware_dispatch(app_config, tmp_path, monkeypatch):
    monkeypatch.setattr(huessen_epf1301, "release_app_image", lambda *a, **k: b"HUESSEN")
    monkeypatch.setattr(seeedstudio_e1004, "release_app_image", lambda *a, **k: b"SEEED_IMG")
    f7_img = tmp_path / "hokku-bigme_f7-1.0.0.img"
    f7_img.write_bytes(b"AWIH" + b"BIGME_IMG")
    monkeypatch.setattr(bigme_f7, "firmware_image_file", lambda: f7_img)
    monkeypatch.setattr(bigme_f13_firmware, "firmware_image_file", lambda: None)
    client = _client(_bare_state(app_config), tmp_path)
    # No model -> huessen (back-compat); explicit model -> that model's bytes.
    assert client.get("/hokku/firmware.bin").data == b"HUESSEN"
    assert client.get("/hokku/firmware.bin?model=seeedstudio_e1004").data == b"SEEED_IMG"
    f7 = client.get("/hokku/firmware.bin?model=bigme_f7")
    assert f7.data == b"AWIHBIGME_IMG"
    assert "X-Firmware-Version" not in f7.headers
    assert (
        client.get("/hokku/firmware.bin", headers={"X-Screen-Model": "bigme_f7"}).data
        == b"AWIHBIGME_IMG"
    )
    # No F13 build on this server: an F13 gets nothing, never the F7 image.
    assert client.get("/hokku/firmware.bin?model=bigme_f13").status_code == 404


def test_f13_local_setup_download_is_pinned_and_production_only(app_config, tmp_path, monkeypatch):
    from tests.test_f13_bootstrap import make_image  # noqa: PLC0415

    # Use the real validation chain, with the same synthetic loader as the USB tests.
    monkeypatch.setattr(f13_bootstrap, "LOADER_SHA256", hashlib.sha256(b"loader").hexdigest())
    monkeypatch.setattr(bigme_f13_firmware, "_DEV_FIRMWARE_DIR", tmp_path / "empty")
    monkeypatch.setattr(bigme_f13_firmware, "_INSTALLED_FIRMWARE_DIR", tmp_path / "empty")
    folder = tmp_path / "library"
    folder.mkdir()
    client = _client(_bare_state(replace(app_config, firmware_dir=str(folder))), tmp_path)
    endpoint = "/hokku/api/flash/f13/image"
    url = endpoint + "?confirm_model=bigme_f13"
    rejected = (
        make_image(board=b"bigme_f7"),
        make_image(trial=True),
        make_image(trial=True, app_tail=b"HOKKU_GUARDED:1;"),
    )
    for i, bad in enumerate(rejected):
        (folder / f"hokku-bigme_f13-1.2.{i}.img").write_bytes(bad)
    assert client.get(url).status_code == 404

    candidate = folder / "hokku-bigme_f13-1.3.0.img"
    image = make_image()
    candidate.write_bytes(image)
    (folder / "hokku-bigme_f13-1.4.0.img").write_bytes(make_image(app_tail=b"new"))
    FirmwareStore(folder).set_pin("bigme_f13", "1.3.0")
    assert client.get(endpoint).status_code == 400
    assert client.get(endpoint + "?confirm_model=bigme_f7").status_code == 400
    result = client.get(url)
    assert result.data == image == client.get("/hokku/firmware.bin?model=bigme_f13").data
    assert candidate.name in result.headers["Content-Disposition"]
    assert result.headers["X-Image-SHA256"] == hashlib.sha256(image).hexdigest()
    # Simulate a replaced file after resolution. Filename/metadata alone cannot admit it.
    monkeypatch.setattr(FirmwareStore, "effective_file", lambda self, model: candidate)
    candidate.write_bytes(make_image(trial=True))
    assert client.get(url).status_code == 409


def test_f13_disallows_cross_model_flash_and_download_requests(app_config, tmp_path):
    state = _bare_state(app_config)
    client = _client(state, tmp_path)
    for route, body in (
        ("start", {"screen_model": "bigme_f13"}),
        ("start", {"confirm_model": "bigme_f13"}),
        ("start_f7", {"confirm_model": "bigme_f7", "screen_model": "bigme_f13"}),
    ):
        result = client.post(f"/hokku/api/flash/{route}", json={"port": "COM7", **body})
        assert result.status_code == 400
    assert state.flash_jobs.status() is None
    result = client.get(
        "/hokku/firmware.bin?model=bigme_f7", headers={"X-Screen-Model": "bigme_f13"}
    )
    assert result.status_code == 400


def test_firmware_bin_refuses_an_f13_build_named_as_f7(app_config, tmp_path, monkeypatch):
    f13_as_f7 = tmp_path / "hokku-bigme_f7-1.0.0.img"
    f13_as_f7.write_bytes(b"AWIH" + b"\x00" * 16 + b"HOKKU_TARGET:bigme_f13;\x00")
    monkeypatch.setattr(bigme_f7, "firmware_image_file", lambda: f13_as_f7)
    monkeypatch.setattr(bigme_f7, "bundled_firmware_version", lambda: "1.0.0")
    assert flask_app_mod.firmware_registry.bundled_firmware_versions()["bigme_f7"] is None
    client = _client(_bare_state(app_config), tmp_path)
    assert client.get("/hokku/firmware.bin?model=bigme_f7").status_code == 404


def test_firmware_bin_unknown_model_404(app_config, tmp_path):
    client = _client(_bare_state(app_config), tmp_path)
    assert client.get("/hokku/firmware.bin?model=nonesuch").status_code == 404


def test_bigme_firmware_module_discovers_release_image(tmp_path, monkeypatch):
    # The release artifact is hokku-bigme_f7-<version>.img in the shared
    # firmware/release/ dir; the module serves it verbatim (no slicing) and
    # parses the version from the filename (build artifacts aren't committed,
    # so this must not depend on a real build being present on disk).
    (tmp_path / "hokku-bigme_f7-1.2.2.img").write_bytes(b"X" * 1_000_000)
    monkeypatch.setattr(bigme_f7_firmware, "_DEV_FIRMWARE_DIR", tmp_path)
    monkeypatch.setattr(bigme_f7_firmware, "_INSTALLED_FIRMWARE_DIR", tmp_path / "nonexistent")

    img = bigme_f7.release_app_image()
    assert img == b"X" * 1_000_000
    fw_file = bigme_f7.firmware_image_file()
    assert fw_file is not None
    assert img == fw_file.read_bytes()
    assert bigme_f7.bundled_firmware_version() == "1.2.2"


def test_bigme_firmware_module_picks_highest_version(tmp_path, monkeypatch):
    # Regression: firmware/release/ is not pruned between builds, so several
    # versions coexist. This used to be a plain sorted() over the filenames,
    # which ranks ...-1.2.9.img above ...-1.2.10.img ('9' > '1' at the first
    # differing character) — so the moment the minor version reached double
    # digits the server silently served and flashed the OLDER build. Mirrors
    # test_merged_firmware_file_picks_highest on the ESP32 side.
    for name in (
        "hokku-bigme_f7-1.2.4.img",
        "hokku-bigme_f7-1.2.9.img",
        "hokku-bigme_f7-1.2.10.img",
        "ignore.txt",
    ):
        (tmp_path / name).write_bytes(b"\x00")
    monkeypatch.setattr(bigme_f7_firmware, "_DEV_FIRMWARE_DIR", tmp_path)
    monkeypatch.setattr(bigme_f7_firmware, "_INSTALLED_FIRMWARE_DIR", tmp_path / "nonexistent")

    picked = bigme_f7.firmware_image_file()
    assert picked is not None
    assert picked.name == "hokku-bigme_f7-1.2.10.img"
    assert bigme_f7.bundled_firmware_version() == "1.2.10"


def test_status_reports_per_model_firmware_versions(app_config, tmp_path, monkeypatch):
    monkeypatch.setattr(huessen_epf1301, "bundled_firmware_version", lambda *a, **k: "1.2.9")
    monkeypatch.setattr(seeedstudio_e1004, "bundled_firmware_version", lambda *a, **k: "1.2.0")
    monkeypatch.setattr(bigme_f7, "bundled_firmware_version", lambda *a, **k: "1.0.0")
    monkeypatch.setattr(bigme_f13_firmware, "firmware_image_file", lambda: None)
    monkeypatch.setattr(bigme_f13_firmware, "bundled_firmware_version", lambda: "0.1.0")
    client = _client(_bare_state(app_config), tmp_path)
    body = client.get("/hokku/api/status").get_json()
    assert body["bundled_firmware_versions"] == {
        "huessen_epf1301": "1.2.9",
        "seeedstudio_e1004": "1.2.0",
        "bigme_f7": "1.0.0",
        "bigme_f13": "0.1.0",
    }


def test_flash_devices_reports_ch340_as_ambiguous_bigme(app_config, tmp_path, monkeypatch):
    # firmware must be present so the /flash/devices route doesn't 503.
    fw = tmp_path / "hokku-huessen_epf1301-1.2.9.bin"
    fw.write_bytes(b"\x00" * (APP_OFFSET + 256))
    monkeypatch.setattr(huessen_epf1301, "merged_firmware_file", lambda *a, **k: fw)
    monkeypatch.setattr(
        huessen_epf1301,
        "scan_devices",
        lambda **k: [
            {
                "port": "COM7",
                "description": "USB-SERIAL CH340",
                "vid": 0x1A86,
                "pid": 0x7523,
                "is_esp32": False,
            },
            {
                "port": "COM3",
                "description": "ESP32-S3",
                "vid": 0x303A,
                "pid": 0x1001,
                "is_esp32": True,
                "model": "huessen_epf1301",
            },
            {
                "port": "COM12",
                "description": "USB-SERIAL CH340K",
                "vid": 0x1A86,
                "pid": 0x7522,
                "is_esp32": True,
                "model": "seeedstudio_e1004",
            },
        ],
    )
    client = _client(_bare_state(app_config), tmp_path)
    devs = {d["port"]: d for d in client.get("/hokku/api/flash/devices").get_json()["devices"]}
    # CH340 1A86:7523 is shared by the F7 and F13: reported as a Bigme frame with
    # both candidates, never as one specific model.
    assert devs["COM7"]["is_bigme_ch340"] is True
    assert devs["COM7"]["bigme_candidates"] == ["bigme_f7", "bigme_f13"]
    assert "is_bigme_f7" not in devs["COM7"]
    assert devs["COM3"]["is_bigme_ch340"] is False  # ESP32-S3
    assert devs["COM12"]["is_bigme_ch340"] is False  # E1004's CH340K
    assert devs["COM12"]["bigme_candidates"] == []


def test_flash_devices_scan_recognises_every_esp32_model(app_config, tmp_path, monkeypatch):
    # The web scan is not told the model, so it must match every ESP32 screen's
    # USB id, not just huessen's (#45).
    fw = tmp_path / "hokku-huessen_epf1301-1.2.9.bin"
    fw.write_bytes(b"\x00" * (APP_OFFSET + 256))
    monkeypatch.setattr(huessen_epf1301, "merged_firmware_file", lambda *a, **k: fw)
    seen = {}

    def fake_scan(**kwargs):
        seen.update(kwargs)
        return []

    monkeypatch.setattr(huessen_epf1301, "scan_devices", fake_scan)
    client = _client(_bare_state(app_config), tmp_path)
    assert client.get("/hokku/api/flash/devices").status_code == 200
    assert {s.model_id for s in seen["specs"]} == {"huessen_epf1301", "seeedstudio_e1004"}


# ── ServeScheduler: OTA pending flag ──────────────────────────────────────────


def test_ota_pending_is_one_shot(app_config):
    _, sched = _sched(app_config)
    assert sched.is_ota_pending("a") is False
    sched.set_ota_pending("a", True)
    assert sched.is_ota_pending("a") is True
    assert sched.take_ota_pending("a") is True
    # consumed
    assert sched.take_ota_pending("a") is False
    assert sched.is_ota_pending("a") is False


def test_ota_pending_can_be_cleared(app_config):
    _, sched = _sched(app_config)
    sched.set_ota_pending("a", True)
    sched.set_ota_pending("a", False)
    assert sched.is_ota_pending("a") is False


def test_ota_pending_persists_across_reload(app_config):
    mgr, sched = _sched(app_config)
    sched.set_ota_pending("a", True)
    reloaded = ServeScheduler(mgr)
    assert reloaded.is_ota_pending("a") is True


# ── ServeScheduler: OTA error ─────────────────────────────────────────────────


def test_ota_error_recorded_and_sticky_then_cleared(app_config):
    _, sched = _sched(app_config)
    sched.record_ota_error("a", "boom")
    assert sched.screens()["a"].ota_error == "boom"
    assert sched.screens()["a"].ota_error_at is not None
    # A normal poll must NOT wipe the error.
    sched.record_screen_call("a", "1.2.3.4", 60, None, None, {"fw": "1.0.0"})
    assert sched.screens()["a"].ota_error == "boom"
    # Explicit clear.
    sched.clear_ota_error("a")
    assert sched.screens()["a"].ota_error is None
    assert sched.screens()["a"].ota_error_at is None


def test_ota_error_persists_across_reload(app_config):
    mgr, sched = _sched(app_config)
    sched.record_ota_error("a", "boom")
    reloaded = ServeScheduler(mgr)
    assert reloaded.screens()["a"].ota_error == "boom"


# ── POST /hokku/api/screens/<name>/update + serve_binary signalling ───────────


def test_f13_guarded_to_production_keeps_history_and_requires_advertised_ota(
    app_config, tmp_path, monkeypatch
):
    monkeypatch.setattr(bigme_f13_firmware, "firmware_image_file", lambda: None)
    monkeypatch.setattr(bigme_f13_firmware, "bundled_firmware_version", lambda: "1.4.0")
    state = _bare_state(replace(app_config, firmware_dir=str(tmp_path / "fw")))
    client = _client(state, tmp_path)
    api = "/hokku/api/screens/bigme-f13"
    guarded = {
        "X-Screen-Name": "bigme-f13",
        "X-Screen-Model": "bigme_f13",
        "X-Firmware-Version": "1.2.5",
    }
    before = int(time.time())
    keep = client.get("/hokku/screen/", headers=guarded)
    assert keep.status_code == 404
    assert before <= int(keep.headers["X-Server-Time-Epoch"]) <= int(time.time())
    assert client.patch(api + "/config", json={"orientation": "portrait"}).status_code == 200
    assert client.post(api + "/rename", json={"name": "Den"}).status_code == 409
    assert client.post(api + "/update", json={"enabled": True}).status_code == 409
    first = client.get("/hokku/api/status").get_json()["screens"]["bigme-f13"]
    assert first["mac"] is None and not first["renamable"] and not first["ota_capable"]
    assert not first["nvs_override_capable"]

    # Previous servers let a USB-only screen queue an update. Do not apply it
    # on the first production poll, even after a server restart.
    state.scheduler.set_ota_pending("bigme-f13", True)
    state.scheduler = ServeScheduler(state.manager)
    production = {
        **guarded,
        "X-Screen-Mac": "02:12:34:ab:cd:ef",
        "X-Firmware-Version": "1.3.0",
        "X-Battery-mV": "3770",
        "X-Frame-State": '{"ota":0,"bat_mv":4291}',
    }
    client.get("/hokku/screen/", headers=production)
    second = client.get("/hokku/api/status").get_json()["screens"]["bigme-f13"]
    assert second["request_count"] == 2 and second["orientation"] == "portrait"
    assert second["renamable"] and not second["ota_capable"] and not second["ota_pending"]
    assert second["battery_mv"] == 4291 and second["battery_percent"] is None
    assert client.post(api + "/update", json={"enabled": True}).status_code == 409
    assert client.post(api + "/rename", json={"name": "Den"}).status_code == 200

    state.scheduler = ServeScheduler(state.manager)
    production["X-Frame-State"] = '{"ota":1}'
    del production["X-Battery-mV"]
    result = client.get("/hokku/screen/", headers=production)
    assert result.headers["X-Screen-Name"] == "Den"
    screens = client.get("/hokku/api/status").get_json()["screens"]
    assert list(screens) == ["Den"]
    assert screens["Den"]["request_count"] == 3 and screens["Den"]["orientation"] == "portrait"
    assert screens["Den"]["ota_capable"] and not screens["Den"]["nvs_override_capable"]
    assert screens["Den"]["battery_mv"] == 4291 and screens["Den"]["battery_percent"] is None
    update = "/hokku/api/screens/Den/update"
    assert client.post(update, json={"enabled": True}).get_json()["ota_pending"] is True

    # A missing or negative capability must not inherit the last OTA flag.
    for raw in (None, '{"ota":"0"}', '{"ota":0}'):
        if raw is None:
            production.pop("X-Frame-State", None)
        else:
            production["X-Frame-State"] = raw
        client.get("/hokku/screen/", headers=production)
        latest = client.get("/hokku/api/status").get_json()["screens"]["Den"]
        assert not latest["ota_capable"] and not latest["ota_pending"]
        assert client.post(update, json={"enabled": True}).status_code == 409


def test_f13_ota_signal_requires_a_new_request_after_conversion(
    app_config, tmp_path, monkeypatch, make_test_image
):
    monkeypatch.setattr(bigme_f13_firmware, "firmware_image_file", lambda: None)
    monkeypatch.setattr(bigme_f13_firmware, "bundled_firmware_version", lambda: "1.4.0")
    state = _bare_state(replace(app_config, firmware_dir=str(tmp_path / "fw")))
    state.manager.set_known_models({"bigme_f13"})
    make_test_image(Path(app_config.upload_dir) / "frame.png")
    state.manager.sync()
    state.manager.wait_for_idle()
    client = _client(state, tmp_path)
    headers = {
        "X-Screen-Name": "bigme-f13",
        "X-Screen-Model": "bigme_f13",
        "X-Screen-Mac": "02:12:34:ab:cd:ef",
        "X-Firmware-Version": "1.3.0",
        "X-Frame-State": '{"ota":0}',
    }
    client.get("/hokku/screen/", headers=headers)
    state.scheduler.set_ota_pending("bigme-f13", True)
    headers["X-Frame-State"] = '{"ota":1}'
    first = client.get("/hokku/screen/", headers=headers)
    assert first.status_code == 200 and "X-Firmware-Update" not in first.headers
    client.post("/hokku/api/screens/bigme-f13/update", json={"enabled": True})
    next_poll = client.get("/hokku/screen/", headers=headers)
    assert next_poll.headers["X-Firmware-Update"] == "1.4.0"


@pytest.mark.parametrize("initial", ["1.3.0", "1.4.0"], ids=["upgrade", "reflash"])
@pytest.mark.parametrize("factory", [False, True], ids=["paired", "factory"])
def test_f13_waits_for_confirmed_boot_after_one_signal(
    app_config, tmp_path, monkeypatch, make_test_image, initial, factory
):
    monkeypatch.setattr(bigme_f13_firmware, "firmware_image_file", lambda: None)
    monkeypatch.setattr(bigme_f13_firmware, "bundled_firmware_version", lambda: "1.4.0")
    state = _bare_state(replace(app_config, firmware_dir=str(tmp_path / "fw")))
    state.manager.set_known_models({"bigme_f13"})
    make_test_image(Path(app_config.upload_dir) / "frame.png")
    state.manager.sync()
    state.manager.wait_for_idle()
    client = _client(state, tmp_path)
    url = "/hokku/screen/"
    api = "/hokku/api/screens/"
    headers = {
        "X-Screen-Name": "Den",
        "X-Screen-Model": "bigme_f13",
        "X-Screen-Mac": "02:12:34:ab:cd:ef",
        "X-Firmware-Version": initial,
        "X-Frame-State": '{"ota":1}',
    }
    body: dict[str, object] = {"enabled": True}
    if factory:
        headers["X-Frame-State"] = '{"ota":1,"ota_oem":1}'
        body.update(replace_factory=True, mac=headers["X-Screen-Mac"], target="1.4.0")
    assert client.get(url, headers=headers).status_code == 200
    assert client.post(api + "Den/update", json=body).status_code == 200
    state.scheduler = ServeScheduler(state.manager)
    signal = client.get(url, headers=headers)
    assert signal.headers["X-Firmware-Update"] == "1.4.0"
    assert signal.headers.get("X-Replace-Factory") == ("1" if factory else None)
    assert state.scheduler.is_ota_pending("Den")
    assert client.post(api + "Den/rename", json={"name": "Hall"}).status_code == 200

    # The first boot still uses the old name. It must not clear a previous
    # error or acknowledge the update just because the version now matches.
    state.scheduler.record_ota_error("Hall", "previous failure")
    headers["X-Firmware-Version"] = "1.4.0"
    headers["X-Frame-State"] = '{"ota":0,"ota_trial":1}'
    trial = client.get(url, headers=headers)
    assert trial.headers["X-Screen-Name"] == "Hall"
    assert "X-Firmware-Update" not in trial.headers
    assert "X-Replace-Factory" not in trial.headers
    screen = client.get("/hokku/api/status").get_json()["screens"]["Hall"]
    assert screen["ota_pending"] and screen["ota_awaiting_confirmation"]
    assert not screen["ota_capable"] and screen["ota_error"] == "previous failure"
    assert client.post(api + "Hall/update", json={"enabled": True}).status_code == 409

    state.scheduler = ServeScheduler(state.manager)
    headers["X-Screen-Name"] = "Hall"
    for raw in ('{"ota":0,"ota_trial":1}', '{"ota":1,"ota_trial":1}'):
        headers["X-Frame-State"] = raw
        assert "X-Firmware-Update" not in client.get(url, headers=headers).headers
        assert state.scheduler.is_ota_pending("Hall")

    # A normal poll from the previous slot would be a rollback. A matching
    # confirmed poll is success even when there is no fresh image to serve.
    headers["X-Frame-State"] = '{"ota":1}'
    with monkeypatch.context() as patch:
        patch.setattr(state.manager, "panel_bytes_for_model_orientation", lambda *args: None)
        before = int(time.time())
        keep = client.get(url, headers=headers)
        assert keep.status_code == 503 and "X-Firmware-Update" not in keep.headers
        assert before <= int(keep.headers["X-Server-Time-Epoch"]) <= int(time.time())
    screen = client.get("/hokku/api/status").get_json()["screens"]["Hall"]
    assert not screen["ota_pending"] and not screen["ota_awaiting_confirmation"]
    assert screen["ota_capable"] and screen["ota_error"] is None
    assert "X-Firmware-Update" not in client.get(url, headers=headers).headers
    # The next update is paired and must not reuse the first opt-in.
    assert client.post(api + "Hall/update", json={"enabled": True}).status_code == 200
    paired = client.get(url, headers=headers)
    assert paired.headers["X-Firmware-Update"] == "1.4.0"
    assert "X-Replace-Factory" not in paired.headers


def test_f13_factory_consent_is_explicit_and_bound_to_frame_and_target(
    app_config, tmp_path, monkeypatch, make_test_image
):
    selected = "1.2.9"
    monkeypatch.setattr(bigme_f13_firmware, "firmware_image_file", lambda: None)
    monkeypatch.setattr(bigme_f13_firmware, "bundled_firmware_version", lambda: selected)
    state = _bare_state(replace(app_config, firmware_dir=str(tmp_path / "fw")))
    state.manager.set_known_models({"bigme_f13"})
    make_test_image(Path(app_config.upload_dir) / "frame.png")
    state.manager.sync()
    state.manager.wait_for_idle()
    client = _client(state, tmp_path)
    update = "/hokku/api/screens/Den/update"
    mac = "02:12:34:ab:cd:ef"
    other_mac = "02:12:34:ab:cd:01"
    headers = {
        "X-Screen-Name": "Den",
        "X-Screen-Model": "bigme_f13",
        "X-Screen-Mac": mac,
        "X-Firmware-Version": "1.2.8",
        "X-Frame-State": '{"ota":1,"ota_oem":1}',
    }
    consent = {"enabled": True, "replace_factory": True, "mac": mac, "target": selected}

    def no_signal(changes=None, status=200):
        r = client.get("/hokku/screen/", headers={**headers, **(changes or {})})
        assert r.status_code == status
        assert "X-Replace-Factory" not in r.headers and "X-Firmware-Update" not in r.headers

    no_signal({"X-Frame-State": '{"ota":0}', "X-Firmware-Version": "1.2.7"})
    assert client.post(update, json=consent).status_code == 409
    no_signal()
    for body in ({"enabled": True}, {"replace_factory": False}, {}):
        assert client.post(update, json=body).status_code == 409
    for invalid in (1, "true", None):
        assert client.post(update, json={"replace_factory": invalid}).status_code == 400
    for omitted in ("mac", "target"):
        partial = {k: v for k, v in consent.items() if k != omitted}
        assert client.post(update, json=partial).status_code == 409
    for stale in ({"mac": other_mac}, {"target": "1.3.0"}):
        assert client.post(update, json={**consent, **stale}).status_code == 409
    no_signal()

    assert client.post(update, json=consent).status_code == 200
    no_signal({"X-Screen-Mac": other_mac})
    no_signal({"X-Screen-Model": "bigme_f7"}, status=409)
    no_signal({"X-Screen-Mac": ""}, status=409)
    with monkeypatch.context() as patch:
        patch.setattr(state.manager, "panel_bytes_for_model_orientation", lambda *args: None)
        no_signal(status=503)
    assert state.scheduler.is_ota_pending("Den")
    assert client.post(update, json={"enabled": False}).status_code == 200
    state.scheduler = ServeScheduler(state.manager)
    no_signal()

    assert client.post(update, json=consent).status_code == 200
    selected = "1.3.0"
    no_signal()
    selected = "1.2.9"
    no_signal()
    assert not state.scheduler.is_ota_pending("Den")

    # A change of fallback in either direction invalidates the request.
    assert client.post(update, json=consent).status_code == 200
    no_signal({"X-Frame-State": '{"ota":1}'})
    assert client.post(update, json=consent).status_code == 409
    assert client.post(update, json={"enabled": True}).status_code == 200
    state.scheduler = ServeScheduler(state.manager)
    no_signal()
    assert not state.scheduler.is_ota_pending("Den")


def test_f13_foreign_polls_cannot_claim_or_create_ota_work(app_config, tmp_path, monkeypatch):
    monkeypatch.setattr(bigme_f13_firmware, "firmware_image_file", lambda: None)
    monkeypatch.setattr(bigme_f13_firmware, "bundled_firmware_version", lambda: "1.4.0")
    state = _bare_state(replace(app_config, firmware_dir=str(tmp_path / "fw")))
    client = _client(state, tmp_path)
    url = "/hokku/screen/"
    update = "/hokku/api/screens/Den/update"
    headers = {
        "X-Screen-Name": "Den",
        "X-Screen-Model": "bigme_f13",
        "X-Firmware-Version": "1.3.0",
        "X-Frame-State": '{"ota":1}',
    }
    client.get(url, headers=headers)
    assert client.post(update, json={"enabled": True}).status_code == 409
    headers["X-Screen-Mac"] = "02:12:34:ab:cd:ef"
    client.get(url, headers=headers)
    assert client.post(update, json={"enabled": True}).status_code == 200

    headers["X-Firmware-Version"] = "1.4.0"
    headers["X-Frame-State"] = '{"ota":0,"ota_trial":1}'
    for conflict in ({"X-Screen-Model": "bigme_f7"}, {"X-Screen-Mac": ""}):
        assert client.get(url, headers={**headers, **conflict}).status_code == 409
    headers["X-Screen-Mac"] = "02:12:34:ab:cd:01"
    other = client.get(url, headers=headers)
    assert other.headers["X-Screen-Name"] == "Den-2"
    screens = client.get("/hokku/api/status").get_json()["screens"]
    assert screens["Den"]["ota_pending"] and not screens["Den"]["ota_awaiting_confirmation"]
    assert screens["Den"]["screen_model"] == "bigme_f13"
    assert not screens["Den-2"]["ota_pending"]


@pytest.mark.parametrize("model", ["bigme_f13", "bigme_f7", "huessen_epf1301", "seeedstudio_e1004"])
def test_only_ota_esp32_can_migrate_server_url(flash_client, model):
    url = "http://192.168.1.20:8080/hokku/screen/"
    headers = {"X-Screen-Name": "Den", "X-Screen-Model": model}
    endpoint = "/hokku/api/screens/Den/config"
    for ota in (0, 1):
        headers["X-Frame-State"] = json.dumps({"ota": ota})
        flash_client.get("/hokku/screen/", headers=headers)
        allowed = ota == 1 and model in ("huessen_epf1301", "seeedstudio_e1004")
        result = flash_client.patch(endpoint, json={"server_url_override": url})
        assert result.status_code == (200 if allowed else 409)
        screen = flash_client.get("/hokku/api/status").get_json()["screens"]["Den"]
        assert screen["nvs_override_capable"] is allowed
        assert screen["server_url_override"] == (url if allowed else None)


def test_update_toggle_requires_bundled_firmware(app_config, tmp_path, monkeypatch):
    # No firmware for ANY model (frame-1 hasn't reported a model yet) -> blocked.
    monkeypatch.setattr(huessen_epf1301, "bundled_firmware_version", lambda *a, **k: None)
    monkeypatch.setattr(seeedstudio_e1004, "bundled_firmware_version", lambda *a, **k: None)
    monkeypatch.setattr(bigme_f7, "bundled_firmware_version", lambda *a, **k: None)
    monkeypatch.setattr(bigme_f13_firmware, "bundled_firmware_version", lambda: None)
    client = _client(_bare_state(app_config), tmp_path)
    r = client.post("/hokku/api/screens/frame-1/update", json={"enabled": True})
    assert r.status_code == 409


def test_serve_binary_retries_upgrade_until_confirmed(
    app_config, make_test_image, tmp_path, monkeypatch
):
    monkeypatch.setattr(huessen_epf1301, "bundled_firmware_version", lambda *a, **k: "9.9.9")
    state = _state_with_image(app_config, make_test_image)
    client = _client(state, tmp_path)
    assert (
        client.post("/hokku/api/screens/frame-1/update", json={"enabled": True}).status_code == 200
    )

    old = {
        "X-Screen-Name": "frame-1",
        "X-Screen-Model": "huessen_epf1301",
        "X-Firmware-Version": "1.0.0",
        "X-Frame-State": json.dumps({"fw": "1.0.0", "ota": 1}),
    }
    # An upgrade re-signals every poll while the device is still on the old version
    # (so a dropped download self-heals) — not one-shot.
    assert client.get("/hokku/screen/", headers=old).headers.get("X-Firmware-Update") == "9.9.9"
    assert client.get("/hokku/screen/", headers=old).headers.get("X-Firmware-Update") == "9.9.9"
    assert state.scheduler.is_ota_pending("frame-1") is True

    # Once the device reports the target version the update is confirmed: no more
    # signal, and the pending flag clears.
    new = {
        **old,
        "X-Firmware-Version": "9.9.9",
        "X-Frame-State": json.dumps({"fw": "9.9.9", "ota": 1}),
    }
    r = client.get("/hokku/screen/", headers=new)
    assert "X-Firmware-Update" not in r.headers
    assert state.scheduler.is_ota_pending("frame-1") is False


def test_serve_binary_upgrade_gives_up_after_cap(
    app_config, make_test_image, tmp_path, monkeypatch
):
    monkeypatch.setattr(huessen_epf1301, "bundled_firmware_version", lambda *a, **k: "9.9.9")
    state = _state_with_image(app_config, make_test_image)
    client = _client(state, tmp_path)
    client.post("/hokku/api/screens/frame-1/update", json={"enabled": True})
    headers = {
        "X-Screen-Name": "frame-1",
        "X-Screen-Model": "huessen_epf1301",
        "X-Firmware-Version": "1.0.0",
        "X-Frame-State": json.dumps({"fw": "1.0.0", "ota": 1}),
    }
    # Device never reaches the target: signals up to the cap, then gives up + errors.
    for _ in range(OTA_MAX_ATTEMPTS):
        assert client.get("/hokku/screen/", headers=headers).headers.get("X-Firmware-Update") == (
            "9.9.9"
        )
    r = client.get("/hokku/screen/", headers=headers)
    assert "X-Firmware-Update" not in r.headers
    assert state.scheduler.is_ota_pending("frame-1") is False
    assert state.scheduler.screens()["frame-1"].ota_error is not None


def test_serve_binary_reflash_same_version_is_one_shot(
    app_config, make_test_image, tmp_path, monkeypatch
):
    monkeypatch.setattr(huessen_epf1301, "bundled_firmware_version", lambda *a, **k: "9.9.9")
    state = _state_with_image(app_config, make_test_image)
    client = _client(state, tmp_path)
    headers = {
        "X-Screen-Name": "frame-1",
        "X-Screen-Model": "huessen_epf1301",
        "X-Firmware-Version": "9.9.9",
        "X-Frame-State": json.dumps({"fw": "9.9.9", "ota": 1}),
    }
    # Device polls first so the server knows it is already on the target version;
    # toggling then is a re-flash (no version change to confirm) -> one-shot.
    client.get("/hokku/screen/", headers=headers)
    client.post("/hokku/api/screens/frame-1/update", json={"enabled": True})
    assert client.get("/hokku/screen/", headers=headers).headers.get("X-Firmware-Update") == "9.9.9"
    r = client.get("/hokku/screen/", headers=headers)
    assert "X-Firmware-Update" not in r.headers
    assert state.scheduler.is_ota_pending("frame-1") is False


def test_serve_binary_no_signal_when_not_capable(
    app_config, make_test_image, tmp_path, monkeypatch
):
    monkeypatch.setattr(
        huessen_epf1301, "release_app_header", lambda *a, **k: _make_app_header(b"9.9.9")
    )
    # Needed for the /update POST below: it 409s ("no bundled firmware") unless
    # a version is discoverable, which normally comes from a real release file.
    monkeypatch.setattr(huessen_epf1301, "bundled_firmware_version", lambda *a, **k: "9.9.9")
    state = _state_with_image(app_config, make_test_image)
    client = _client(state, tmp_path)
    client.post("/hokku/api/screens/frame-1/update", json={"enabled": True})

    # No "ota" flag in frame-state -> pre-OTA firmware -> never signalled.
    headers = {
        "X-Screen-Name": "frame-1",
        "X-Screen-Model": "huessen_epf1301",
        "X-Frame-State": json.dumps({"fw": "1.0.0"}),
    }
    r = client.get("/hokku/screen/", headers=headers)
    assert "X-Firmware-Update" not in r.headers
    # Pending flag is preserved (not consumed) so the UI still shows it.
    assert state.scheduler.is_ota_pending("frame-1") is True


def test_serve_binary_no_signal_when_not_pending(
    app_config, make_test_image, tmp_path, monkeypatch
):
    monkeypatch.setattr(
        huessen_epf1301, "release_app_header", lambda *a, **k: _make_app_header(b"9.9.9")
    )
    state = _state_with_image(app_config, make_test_image)
    client = _client(state, tmp_path)
    headers = {
        "X-Screen-Name": "frame-1",
        "X-Screen-Model": "huessen_epf1301",
        "X-Frame-State": json.dumps({"fw": "1.0.0", "ota": 1}),
    }
    r = client.get("/hokku/screen/", headers=headers)
    assert "X-Firmware-Update" not in r.headers


def test_serve_binary_serves_pre_multiscreen_firmware_without_model_header(
    app_config, make_test_image, tmp_path
):
    """A frame on firmware older than 1.2.9 sends no X-Screen-Model at all.

    Back then huessen_epf1301 was the only model, so a missing header means
    huessen. Rejecting it stranded every 3-series frame on a 400 with no route
    back: that firmware has no OTA, so it could not be told to update and needed
    a USB reflash just to start showing photos again. Regression test for that.
    """
    state = _state_with_image(app_config, make_test_image)
    client = _client(state, tmp_path)

    resp = client.get("/hokku/screen/", headers={"X-Screen-Name": "old-frame"})

    assert resp.status_code == 200
    assert len(resp.data) > 0
    assert state.scheduler.get_screen_model("old-frame") == "huessen_epf1301"


def test_serve_binary_still_rejects_an_unrecognised_model(app_config, make_test_image, tmp_path):
    """Missing is backward compatibility; present-but-unknown is a real error."""
    state = _state_with_image(app_config, make_test_image)
    client = _client(state, tmp_path)

    resp = client.get(
        "/hokku/screen/",
        headers={"X-Screen-Name": "weird", "X-Screen-Model": "not_a_real_screen"},
    )

    assert resp.status_code == 400
