"""Locate and validate the bundled Bigme F13 (XR872) firmware image.

The release artifact is ``hokku-bigme_f13-<version>.img``: one AWIH image, the
same container the F7 uses. The F7 and the F13 share the SoC, the CH340 bridge
and the AWIH boot-header layout, so a renamed F7 image looks plausible on the
outside. A file only counts as F13 firmware when
:func:`hokku.screens.bigme_f13.bootstrap.validate_image` accepts its bytes: a
structurally valid AWIH container whose app section carries the NUL-terminated
``HOKKU_TARGET:bigme_f13;`` marker. Files that fail are left out of every
listing, never picked as the bundled default and never served, so neither a
renamed F7 image nor a truncated download can reach an F13.

Validation reads the whole file, so its result is cached per (path, mtime,
size). The firmware library lists these files on every screen poll.

Searched for in the shared bundled dirs (see
:data:`hokku.common.firmware_paths.BUNDLED_FIRMWARE_DIRS`): the repo's
``firmware/release/`` first, then ``/usr/share/hokku-server/firmware/``.
"""

from __future__ import annotations

import functools
import logging
import re
from pathlib import Path

from hokku.common.firmware_paths import BUNDLED_FIRMWARE_DIRS, version_key

logger = logging.getLogger(__name__)

MODEL_ID = "bigme_f13"

# Bundled-artifact search dirs. Module-level so tests can monkeypatch them.
_DEV_FIRMWARE_DIR, _INSTALLED_FIRMWARE_DIR = BUNDLED_FIRMWARE_DIRS

_IMG_GLOB = f"hokku-{MODEL_ID}-*.img"
_IMG_RE = re.compile(rf"^hokku-{MODEL_ID}-(.+)\.img$")


def image_is_valid(data: bytes) -> bool:
    """True if *data* is a real Bigme F13 image, per the F13 bootstrap validator.

    The validator is imported here, not at module load, so listing firmware does
    not pull in the serial flashing stack."""
    from hokku.screens.bigme_f13.bootstrap import validate_image  # noqa: PLC0415

    try:
        validate_image(data)
    except ValueError as e:
        logger.debug("not a valid %s image: %s", MODEL_ID, e)
        return False
    return True


@functools.lru_cache(maxsize=64)
def _file_is_valid(path: str, mtime_ns: int, size: int) -> bool:
    # mtime_ns and size only key the cache: a replaced file gets a new entry.
    try:
        data = Path(path).read_bytes()
    except OSError as e:
        logger.warning("Ignoring unreadable %s firmware %s: %s", MODEL_ID, path, e)
        return False
    ok = image_is_valid(data)
    if not ok:
        logger.warning(
            "Ignoring %s: not a valid %s image (wrong model, truncated or corrupt)",
            Path(path).name,
            MODEL_ID,
        )
    return ok


def file_is_valid(path: Path) -> bool:
    """True if the file at *path* holds a valid F13 image (cached per mtime/size)."""
    try:
        st = path.stat()
    except OSError:
        return False
    return _file_is_valid(str(path), st.st_mtime_ns, st.st_size)


def list_firmware_files(directory: Path) -> list[tuple[str, Path]]:
    """Every ``(version, path)`` valid F13 image in *directory*.

    Files named like F13 artifacts whose contents fail validation are skipped."""
    if not directory.exists():
        return []
    out: list[tuple[str, Path]] = []
    for p in directory.glob(_IMG_GLOB):
        m = _IMG_RE.match(p.name)
        if m and file_is_valid(p):
            out.append((m.group(1), p))
    return out


def firmware_image_file() -> Path | None:
    """The highest-version valid bundled F13 image, or None.

    The dev tree wins over the installed package, as for the other models, and
    versions compare as versions (``1.2.10`` > ``1.2.9``)."""
    for d in (_DEV_FIRMWARE_DIR, _INSTALLED_FIRMWARE_DIR):
        candidates = list_firmware_files(d)
        if candidates:
            return max(candidates, key=lambda vp: version_key(vp[0]))[1]
    return None


def bundled_firmware_version() -> str | None:
    """Version of the bundled F13 image, from its release filename, or None."""
    img = firmware_image_file()
    if img is None:
        return None
    m = _IMG_RE.match(img.name)
    return m.group(1) if m else None


def app_image_from_file(path: Path) -> bytes:
    """The OTA image bytes from *path*, verbatim like the F7: the device's OTA
    client skips the bootloader itself.

    Not validated here: :func:`hokku.screens.firmware_registry.app_image_from_file`
    validates the bytes it read, so one read is checked exactly once."""
    return path.read_bytes()


def release_app_image() -> bytes | None:
    """The bundled F13 OTA image bytes, or None if there is no valid one."""
    img = firmware_image_file()
    if img is None:
        return None
    data = img.read_bytes()
    return data if image_is_valid(data) else None
