"""Production artifacts, package selection and hardware acceptance boundaries."""

import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import release_firmware as release


def _bigme(model="bigme_f13", *, trial=0, guarded=False, version="1.2.6"):
    image = bytearray(0x13100)
    for off in (0, 0x8000, 0x13000):
        image[off : off + 4] = b"AWIH"
    app = f"HOKKU_TARGET:{model};\0HOKKU_TRIAL:{trial};\0{version}\0".encode()
    if guarded:
        app += b"HOKKU_GUARDED:1;\0"
    struct.pack_into("<I", image, 0x8000 + 24, len(app))
    image[0x8040 : 0x8040 + len(app)] = app
    return image


def _esp(project):
    image = bytearray(0x10100)
    image[0] = image[0x10000] = 0xE9
    struct.pack_into("<I12x32s32s", image, 0x10020, 0xABCD5432, b"1.2.6", project)
    return image


@pytest.fixture
def images(tmp_path, monkeypatch):
    tmp_path = tmp_path / "firmware"
    tmp_path.mkdir()
    monkeypatch.setattr(release, "FIRMWARE", tmp_path)
    monkeypatch.setattr(release, "F13_ACCEPTED_VERSION", None)
    output = tmp_path / "release"
    output.mkdir()
    for model in ("bigme_f7", "bigme_f13"):
        (tmp_path / model).mkdir()
        (tmp_path / model / "hokku_version.h").write_text('#define FIRMWARE_VERSION "1.2.6"\n')
        (output / f"hokku-{model}-1.2.6.img").write_bytes(_bigme(model))
    for model, project in [
        ("huessen_epf1301", b"hokku_epaper"),
        ("seeedstudio_e1004", b"hokku_seeedstudio_e1004"),
    ]:
        (tmp_path / model).mkdir()
        (tmp_path / model / "VERSION").write_text("1.2.6\n")
        (output / f"hokku-{model}-1.2.6.bin").write_bytes(_esp(project))
    return output


@pytest.mark.parametrize("accepted", [None, "1.2.5", "1.2.6"])
def test_ci_and_package_select_only_accepted_production(images, monkeypatch, capsys, accepted):
    monkeypatch.setattr(release, "F13_ACCEPTED_VERSION", accepted)
    for suffix in ("-guarded", "-trial", "-trial-network"):
        (images / f"hokku-bigme_f13-1.2.6{suffix}.img").write_bytes(_bigme(trial=1))
    (images / "hokku-bigme_f13-1.2.9.img").write_bytes(_bigme(version="1.2.9"))
    (images / "trial").mkdir()
    (images / "trial" / "hokku-bigme_f13-1.2.6.img").write_bytes(_bigme(trial=1))
    monkeypatch.setattr(sys, "argv", ["release_firmware.py", "artifact", "bigme_f13"])
    release.main()
    expected_path = "path=firmware/release/hokku-bigme_f13-1.2.6.img\n"
    assert capsys.readouterr().out == (expected_path if accepted == "1.2.6" else "")

    package = images.parent / "bundle"
    release.stage(package)
    expected = {
        "hokku-huessen_epf1301-1.2.6.bin",
        "hokku-seeedstudio_e1004-1.2.6.bin",
        "hokku-bigme_f7-1.2.6.img",
    }
    if accepted == "1.2.6":
        expected.add("hokku-bigme_f13-1.2.6.img")
    assert {path.name for path in package.iterdir()} == expected
    release.verify(package)
    (package / "hokku-bigme_f13-1.2.6-guarded.img").write_bytes(_bigme(trial=1, guarded=True))
    with pytest.raises(ValueError, match="Unexpected"):
        release.verify(package)


@pytest.mark.parametrize(
    "wrong",
    [
        _bigme(trial=1),
        _bigme(trial=1, guarded=True),
        _bigme(guarded=True),
        _bigme("bigme_f7"),
        _bigme(version="11.2.6"),
        _bigme() + b"HOKKU_TRIAL:1;\0",
        _bigme() + b"HOKKU_TARGET:bigme_f7;\0",
    ],
    ids=["trial", "guarded", "mixed", "f7", "version", "extra-mode", "extra-target"],
)
def test_renamed_image_rejected_even_after_acceptance(images, monkeypatch, wrong):
    monkeypatch.setattr(release, "F13_ACCEPTED_VERSION", "1.2.6")
    (images / "hokku-bigme_f13-1.2.6.img").write_bytes(wrong)
    with pytest.raises(ValueError, match="Wrong XR872"):
        release.stage(images.parent / "bundle")
    with pytest.raises(ValueError, match="Wrong XR872"):
        release.verify(images)


def test_no_distribution_under_other_model_names(images):
    (images / "hokku-bigme_f7-1.2.6.img").write_bytes(_bigme())
    with pytest.raises(ValueError, match="Wrong XR872"):
        release.stage(images.parent / "bundle")
    (images / "hokku-huessen_epf1301-1.2.6.bin").write_bytes(_esp(b"hokku_seeedstudio_e1004"))
    with pytest.raises(ValueError, match="Wrong merged ESP32"):
        release.stage(images.parent / "second")


def test_huessen_only_local_build_is_not_a_complete_release(images, monkeypatch):
    monkeypatch.setattr(release, "F13_ACCEPTED_VERSION", "1.2.6")
    for model in ("bigme_f7", "bigme_f13", "seeedstudio_e1004"):
        (images / release.filename(model, "1.2.6")).unlink()
    package = images.parent / "bundle"
    release.stage(package)
    assert [p.name for p in package.iterdir()] == ["hokku-huessen_epf1301-1.2.6.bin"]
    with pytest.raises(ValueError, match=r"Missing release firmware: .*bigme_f13"):
        release.verify(package)


def test_appliance_cannot_republish_unaccepted_firmware(images):
    with pytest.raises(ValueError, match="Unexpected"):
        release.verify(images, historical=True)


def test_pinned_pre_marker_f7_is_not_a_new_release(images):
    (images / "hokku-bigme_f13-1.2.6.img").unlink()
    f7 = images / "hokku-bigme_f7-1.2.6.img"
    legacy = _bigme("bigme_f7").replace(b"HOKKU_TARGET:", b"." * 13)
    legacy = legacy.replace(b"HOKKU_TRIAL:", b"." * 12)
    f7.write_bytes(legacy + b"bigme_f7\0")
    release.verify(images, historical=True)
    with pytest.raises(ValueError, match="Wrong XR872"):
        release.verify(images)
