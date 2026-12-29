"""Select production firmware for CI, Debian packages and GitHub releases.

Keep this usable with just the build host's Python (no installed server). The
shared build directory may contain old versions, trials and unrelated files.
Select by exact build input, then check the identity inside the selected file.
"""

from __future__ import annotations

import argparse
import re
import struct
from pathlib import Path

FIRMWARE = Path(__file__).resolve().parents[1] / "firmware"
# Set to the exact F13 firmware version only after explicit hardware acceptance
# in a separate reviewed change. A version bump closes distribution again.
F13_ACCEPTED_VERSION: str | None = None
ESP_PROJECTS = {
    "huessen_epf1301": b"hokku_epaper",
    "seeedstudio_e1004": b"hokku_seeedstudio_e1004",
}
MODELS = (*ESP_PROJECTS, "bigme_f7", "bigme_f13")
VERSION = r"[0-9]+\.[0-9]+\.[0-9]+"


def version_for(model: str) -> str:
    board = FIRMWARE / model
    if model in ESP_PROJECTS:
        version = (board / "VERSION").read_text().strip()
    else:
        header = (board / "hokku_version.h").read_text()
        (version,) = re.findall(r'^#define\s+FIRMWARE_VERSION\s+"([^"]+)"', header, re.M)
    if not re.fullmatch(VERSION, version):
        raise ValueError(f"Invalid production version for {model}: {version!r}")
    return version


def releasable(model: str, version: str) -> bool:
    return model != "bigme_f13" or version == F13_ACCEPTED_VERSION


def filename(model: str, version: str) -> str:
    ext = "bin" if model in ESP_PROJECTS else "img"
    return f"hokku-{model}-{version}.{ext}"


def check_identity(path: Path, model: str, version: str, *, historical: bool = False) -> bytes:
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"Missing or linked firmware: {path}")
    data = path.read_bytes()
    if model in ESP_PROJECTS:
        # Merged ESP-IDF image: first app segment starts with esp_app_desc_t.
        app = 0x10000
        desc = app + 24 + 8
        if (
            data[:1] != b"\xe9"
            or data[app : app + 1] != b"\xe9"
            or data[desc : desc + 4] != b"\x32\x54\xcd\xab"
            or data[desc + 16 : desc + 48].split(b"\0", 1)[0] != version.encode()
            or data[desc + 48 : desc + 80].split(b"\0", 1)[0] != ESP_PROJECTS[model]
        ):
            raise ValueError(f"Wrong merged ESP32 image or version: {path}")
    else:
        # Both Bigmes use AWIH. Require the only target and mode markers to be
        # in the SRAM app, not the loader, padding or XIP. Renaming is not enough.
        app = 0x8000
        xip = 0x13000
        if any(data[offset : offset + 4] != b"AWIH" for offset in (0, app, xip)):
            raise ValueError(f"Invalid XR872 image: {path}")
        end = app + 64 + struct.unpack_from("<I", data, app + 24)[0]
        target = f"HOKKU_TARGET:{model};\0".encode()
        production = b"HOKKU_TRIAL:0;\0"
        # Older, explicitly pinned appliance runs can predate image markers
        # on F7. No unmarked image can enter a new build or an F13 release.
        legacy_f7 = (
            historical
            and model == "bigme_f7"
            and b"HOKKU_TARGET:" not in data
            and b"HOKKU_TRIAL:" not in data
            and b"bigme_f7\0" in data
            and b"bigme_f13\0" not in data
        )
        marked = (
            re.findall(rb"HOKKU_TARGET:[a-z0-9_]+;\0", data) == [target]
            and re.findall(rb"HOKKU_TRIAL:[0-9]+;\0", data) == [production]
            and data.find(target, app + 64, end) >= 0
            and data.find(production, app + 64, end) >= 0
        )
        if (
            end > xip
            or not (marked or legacy_f7)
            or b"HOKKU_GUARDED:1;" in data
            or not re.search(rb"(?<![0-9.])" + re.escape(version.encode()) + rb"\0", data)
        ):
            raise ValueError(f"Wrong XR872 target, mode or version: {path}")
    return data


def stage(directory: Path) -> None:
    """Install into a fresh Debian package tree. Local builds may be Huessen-only."""
    directory.mkdir(parents=True, exist_ok=True)
    if any(directory.iterdir()):
        raise ValueError(f"Refusing to mix firmware with stale files in {directory}")
    for model in MODELS:
        version = version_for(model)
        if not releasable(model, version):
            continue
        source = FIRMWARE / "release" / filename(model, version)
        if model != "huessen_epf1301" and not source.exists():
            continue
        (directory / source.name).write_bytes(check_identity(source, model, version))


def verify(directory: Path, *, historical: bool = False) -> None:
    """Reject missing, additional or swapped assets, including in a finished .deb."""
    expected = {model for model in MODELS if releasable(model, version_for(model))}
    for path in directory.iterdir():
        match = re.fullmatch(rf"hokku-([a-z0-9_]+)-({VERSION})\.(?:bin|img)", path.name)
        if not match or match[1] not in expected:
            raise ValueError(f"Unexpected release file: {path}")
        model, version = match.groups()
        # Manual appliance builds may pin an older CI run. Never extend that
        # exception to the hardware-gated model.
        if not historical or model == "bigme_f13":
            version = version_for(model)
        if path.name != filename(model, version):
            raise ValueError(f"Wrong firmware filename or version: {path}")
        check_identity(path, model, version, historical=historical)
        expected.remove(model)
    if historical:
        expected.discard("bigme_f13")
    if expected:
        raise ValueError(f"Missing release firmware: {', '.join(sorted(expected))}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("models", help="list accepted release models")
    artifact = commands.add_parser("artifact", help="validate a CI build and emit upload outputs")
    artifact.add_argument("model", choices=MODELS)
    install = commands.add_parser("stage", help="install Debian firmware")
    install.add_argument("directory", type=Path)
    check = commands.add_parser("verify", help="check a release or extracted package firmware dir")
    check.add_argument("directory", type=Path)
    check.add_argument("--historical", action="store_true", help="allow older non-F13 versions")
    args = parser.parse_args()
    if args.command == "models":
        for model in MODELS:
            if releasable(model, version_for(model)):
                print(model)
    elif args.command == "artifact":
        version = version_for(args.model)
        image = FIRMWARE / "release" / filename(args.model, version)
        check_identity(image, args.model, version)
        if releasable(args.model, version):
            print(f"path={image.relative_to(FIRMWARE.parent).as_posix()}")
    elif args.command == "stage":
        stage(args.directory)
    else:
        verify(args.directory, historical=args.historical)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as exc:
        raise SystemExit(str(exc)) from exc
