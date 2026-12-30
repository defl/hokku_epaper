"""Bigme F13 firmware in the library, OTA and download paths.

The F7 and F13 share the SoC, the CH340 bridge and the AWIH container, so the
guards that matter are cross-model: a renamed F7 build must never be listed,
pinned, served or admitted as F13 firmware, and an F13 build must never pass as
F7 firmware.

The F13 structural validator belongs to ``hokku.screens.bigme_f13.bootstrap``
and is tested there. Most tests here replace it with a stand-in with the same contract
(``validate_image(bytes) -> None``, ``ValueError`` when invalid) that accepts an
AWIH image carrying the F13 target marker, so these tests exercise the server's
handling of the validator's verdict, not the validator itself.
"""

from __future__ import annotations

from dataclasses import replace
from pathlib import Path

import pytest

from hokku.screens import firmware_registry
from hokku.screens.bigme_f13 import bootstrap
from hokku.screens.bigme_f13 import firmware as f13_firmware
from hokku.webserver import firmware_github
from hokku.webserver.app_state import AppState, build_manager
from hokku.webserver.firmware_library import CHANNEL_STABLE, FirmwareStore
from hokku.webserver.flask_app import create_app
from hokku.webserver.image_classifier import ImageClassifier
from hokku.webserver.serve_scheduler import ServeScheduler

MODEL = "bigme_f13"
F13_MARKER = b"HOKKU_TARGET:bigme_f13;\x00"
real_validate_image = bootstrap.validate_image


def f13_image(tag: bytes = b"") -> bytes:
    return b"AWIH" + b"\x00" * 60 + F13_MARKER + tag


def f7_image(tag: bytes = b"") -> bytes:
    return b"AWIH" + b"\x00" * 60 + tag


@pytest.fixture(autouse=True)
def f13_validator(monkeypatch):
    def validate_image(image: bytes) -> None:
        if image[:4] != b"AWIH":
            raise ValueError("not an AWIH container")
        if F13_MARKER not in image:
            raise ValueError("no bigme_f13 target marker")

    monkeypatch.setattr(bootstrap, "validate_image", validate_image)


@pytest.fixture
def bundled_dirs(tmp_path, monkeypatch):
    dev, inst = tmp_path / "dev", tmp_path / "inst"
    dev.mkdir()
    inst.mkdir()
    monkeypatch.setattr(f13_firmware, "_DEV_FIRMWARE_DIR", dev)
    monkeypatch.setattr(f13_firmware, "_INSTALLED_FIRMWARE_DIR", inst)
    monkeypatch.setattr(firmware_registry, "BUNDLED_FIRMWARE_DIRS", (dev, inst))
    return dev, inst


def test_artifact_name_is_model_specific():
    assert firmware_registry.artifact_name(MODEL, "1.3.0") == "hokku-bigme_f13-1.3.0.img"
    assert MODEL in firmware_registry.known_models()


def test_bundled_default_skips_renamed_f7_and_junk(bundled_dirs):
    dev, _ = bundled_dirs
    (dev / "hokku-bigme_f13-1.2.0.img").write_bytes(f13_image(b"good"))
    (dev / "hokku-bigme_f13-1.9.0.img").write_bytes(f7_image())  # renamed F7 build
    (dev / "hokku-bigme_f13-1.10.0.img").write_bytes(b"\x00" * 64)  # truncated / junk
    assert firmware_registry.firmware_version_for(MODEL) == "1.2.0"
    assert firmware_registry.release_app_image_for(MODEL) == f13_image(b"good")
    assert [v for v, _ in firmware_registry.list_bundled_firmware(MODEL)] == ["1.2.0"]


def test_no_valid_bundled_image_means_no_firmware(bundled_dirs):
    dev, _ = bundled_dirs
    (dev / "hokku-bigme_f13-2.0.0.img").write_bytes(f7_image())
    assert firmware_registry.firmware_version_for(MODEL) is None
    assert firmware_registry.release_app_image_for(MODEL) is None
    assert firmware_registry.release_file_for(MODEL) is None


def test_download_admission_is_cross_model(tmp_path):
    store = FirmwareStore(tmp_path / "fw")
    with pytest.raises(ValueError):
        store.add_download(MODEL, "1.0.0", f7_image(), channel=CHANNEL_STABLE, tag="v1")
    with pytest.raises(ValueError):
        store.add_download("bigme_f7", "1.0.0", f13_image(), channel=CHANNEL_STABLE, tag="v1")
    # Nothing rejected is left behind, staged or final.
    assert list((tmp_path / "fw").glob("hokku-*")) == []


def test_trial_cannot_be_admitted_as_a_legacy_f7_image(tmp_path):
    store = FirmwareStore(tmp_path / "fw")
    with pytest.raises(ValueError):
        store.add_download(
            "bigme_f7", "1.0.0", f7_image(b"HOKKU_TRIAL:1;\0"), channel=CHANNEL_STABLE, tag="v1"
        )
    assert not store.downloaded_variants("bigme_f7")


def test_real_validator_rejects_a_renamed_f7_download(tmp_path, monkeypatch, bundled_dirs):
    # With the real F13 validator in place, an F7-shaped AWIH file is refused too.
    monkeypatch.setattr(bootstrap, "validate_image", real_validate_image)
    store = FirmwareStore(tmp_path / "fw")
    with pytest.raises(ValueError):
        store.add_download(
            MODEL, "1.0.0", f7_image(b"\x00" * 4096), channel=CHANNEL_STABLE, tag="v1"
        )
    assert store.variants(MODEL) == []


def test_downloaded_f13_can_be_pinned_and_served(tmp_path, bundled_dirs):
    store = FirmwareStore(tmp_path / "fw")
    store.add_download(MODEL, "1.1.0", f13_image(b"v110"), channel=CHANNEL_STABLE, tag="v1")
    store.add_download(MODEL, "1.2.0-beta1", f13_image(b"beta"), channel="beta", tag="v2")
    # Newest stable wins without a pin; the beta only through a pin.
    assert store.effective_version(MODEL) == "1.1.0"
    store.set_pin(MODEL, "1.2.0-beta1")
    assert store.effective_version(MODEL) == "1.2.0-beta1"
    assert store.effective_app_image(MODEL) == f13_image(b"beta")
    # The F7 sees none of it.
    assert all(v.version not in {"1.1.0", "1.2.0-beta1"} for v in store.variants("bigme_f7"))


def test_renamed_f7_in_download_dir_is_invisible(tmp_path, bundled_dirs):
    dl = tmp_path / "fw"
    dl.mkdir()
    (dl / "hokku-bigme_f13-9.9.9.img").write_bytes(f7_image())
    store = FirmwareStore(dl)
    assert store.variants(MODEL) == []
    store.set_pin(MODEL, "9.9.9")  # a stale pin to a file that is not F13 firmware
    assert store.effective_version(MODEL) is None
    assert store.effective_app_image(MODEL) is None
    assert store.effective_file(MODEL) is None


def test_bytes_are_revalidated_when_served(tmp_path):
    # A file that changed after it was listed is refused at read time.
    p = tmp_path / "hokku-bigme_f13-1.0.0.img"
    p.write_bytes(f7_image())
    assert firmware_registry.app_image_from_file(MODEL, p) is None
    p.write_bytes(f13_image())
    assert firmware_registry.app_image_from_file(MODEL, p) == f13_image()
    p.unlink()
    assert firmware_registry.app_image_from_file(MODEL, p) is None


def _client(app_config, tmp_path: Path):
    cfg = replace(app_config, firmware_dir=str(tmp_path / "fw"))
    clf = ImageClassifier(cfg)
    mgr = build_manager(cfg, clf)
    state = AppState(cfg, clf, mgr, ServeScheduler(mgr))
    app = create_app(state, config_path=tmp_path / "cfg.json", template_folder=None)
    app.config["TESTING"] = True
    return app.test_client()


def test_ota_endpoint_serves_only_validated_f13(app_config, tmp_path, bundled_dirs):
    client = _client(app_config, tmp_path)
    assert client.get("/hokku/firmware.bin?model=bigme_f13").status_code == 404
    dev, _ = bundled_dirs
    (dev / "hokku-bigme_f13-1.0.0.img").write_bytes(f13_image(b"ota"))
    r = client.get("/hokku/firmware.bin", headers={"X-Screen-Model": MODEL})
    assert r.status_code == 200 and r.data == f13_image(b"ota")
    assert r.headers["X-Firmware-Version"] == "1.0.0"


def test_download_version_matches_bytes_across_pin_change(
    app_config, tmp_path, bundled_dirs, monkeypatch
):
    store = FirmwareStore(tmp_path / "fw")
    for version in ("1.2.8", "1.2.9"):
        store.add_download(
            MODEL, version, f13_image(version.encode()), channel=CHANNEL_STABLE, tag="v1"
        )
    store.set_pin(MODEL, "1.2.8")
    client = _client(app_config, tmp_path)
    read_image = firmware_registry.app_image_from_file

    def change_selection(model, path):
        store.set_pin(MODEL, "1.2.9")
        return read_image(model, path)

    monkeypatch.setattr(firmware_registry, "app_image_from_file", change_selection)
    for version in ("1.2.8", "1.2.9"):
        r = client.get("/hokku/firmware.bin?model=bigme_f13")
        assert r.headers["X-Firmware-Version"] == version
        assert r.data == f13_image(version.encode())
        assert "X-Replace-Factory" not in r.headers


def test_select_refuses_a_version_that_is_not_valid_f13(app_config, tmp_path, bundled_dirs):
    dl = tmp_path / "fw"
    dl.mkdir()
    (dl / "hokku-bigme_f13-9.9.9.img").write_bytes(f7_image())
    client = _client(app_config, tmp_path)
    r = client.post("/hokku/api/firmware/select", json={"model": MODEL, "version": "9.9.9"})
    assert r.status_code == 404
    lib = client.get("/hokku/api/firmware/library").get_json()["models"][MODEL]
    assert lib["available"] == [] and lib["effective"] is None


def test_github_assets_match_f13_img_only(monkeypatch):
    monkeypatch.setattr(
        firmware_github,
        "list_releases",
        lambda repo: [
            {
                "tag_name": "v5",
                "prerelease": False,
                "assets": [
                    {"name": "hokku-bigme_f13-1.0.0.img", "browser_download_url": "u1"},
                    {"name": "hokku-bigme_f13-1.0.0.bin", "browser_download_url": "u2"},
                ],
            }
        ],
    )
    found = firmware_github.available_firmware("o/r", include_prereleases=False)
    assert [(r.model_id, r.asset_name) for r in found] == [(MODEL, "hokku-bigme_f13-1.0.0.img")]
