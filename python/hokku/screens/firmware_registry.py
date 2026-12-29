"""Map a screen ``model_id`` to its OTA firmware provider.

A provider is any module exposing:
  * ``bundled_firmware_version() -> str | None``
  * ``release_app_image() -> bytes | None``
  * ``list_firmware_files(directory) -> list[(version, path)]``
  * ``app_image_from_file(path) -> bytes | None``
  * ``merged_firmware_file()`` (ESP32 ``.bin``) or ``firmware_image_file()``
    (XR872 ``.img``)

XR872 models (the Bigme F7 and F13) share an SoC, a USB bridge and the AWIH
container, so a renamed image of one looks plausible for the other. Every
``.img`` path below therefore checks contents per model, not just the AWIH magic:
an image whose embedded ``HOKKU_TARGET:<model>;`` marker names a different model
is refused everywhere (listing, bundled default, OTA bytes, download admission),
and a provider with an ``image_is_valid(data)`` hook (the F13, whose images must
carry their own marker) must also accept the bytes.

Models without OTA firmware are simply absent from the registry (the lookups
below return ``None``). This mirrors ``DISPLAY_REGISTRY``: adding OTA for a new
model means implementing the two functions and adding one entry here.
"""

from __future__ import annotations

import functools
import logging
import re
from pathlib import Path

from hokku.common.firmware_paths import BUNDLED_FIRMWARE_DIRS
from hokku.screens import bigme_f7, huessen_epf1301, seeedstudio_e1004
from hokku.screens.bigme_f13 import firmware as bigme_f13_firmware

logger = logging.getLogger(__name__)

_PROVIDERS = {
    "huessen_epf1301": huessen_epf1301,
    "seeedstudio_e1004": seeedstudio_e1004,
    "bigme_f7": bigme_f7,
    "bigme_f13": bigme_f13_firmware,
}

#: File extension of each model's release artifact (esp32 merged bin vs XR872 img).
#: Drives both the GitHub-asset filename match and download validation.
_FIRMWARE_EXT = {
    "huessen_epf1301": "bin",
    "seeedstudio_e1004": "bin",
    "bigme_f7": "img",
    "bigme_f13": "img",
}

#: The build-target marker a Hokku XR872 image embeds in its app section: ASCII,
#: ``;``-terminated, then NUL.
_TARGET_MARKER_RE = re.compile(rb"HOKKU_TARGET:([a-z0-9_]+);\x00")


def _img_bytes_ok(model_id: str, data: bytes) -> bool:
    """True if *data* is an acceptable ``.img`` for *model_id*.

    It must start with the AWIH magic, carry no target marker naming another
    model, and pass the provider's own ``image_is_valid`` hook if it has one."""
    if data[:4] != b"AWIH" or b"HOKKU_TRIAL:1;\0" in data:
        return False
    foreign = {m.decode() for m in _TARGET_MARKER_RE.findall(data)} - {model_id}
    if foreign:
        logger.warning("Refusing a %s image built for %s", model_id, ", ".join(sorted(foreign)))
        return False
    hook = getattr(_PROVIDERS[model_id], "image_is_valid", None)
    return hook(data) if hook is not None else True


@functools.lru_cache(maxsize=128)
def _img_file_ok(model_id: str, path: str, mtime_ns: int, size: int) -> bool:
    # mtime_ns and size only key the cache: a replaced file gets a new entry.
    try:
        data = Path(path).read_bytes()
    except OSError:
        return False
    return _img_bytes_ok(model_id, data)


def _img_file_ok_cached(model_id: str, path: Path) -> bool:
    """:func:`_img_bytes_ok` for a file, cached per (path, mtime, size): listings
    run on every screen poll and must not re-read every image each time."""
    try:
        st = path.stat()
    except OSError:
        return False
    return _img_file_ok(model_id, str(path), st.st_mtime_ns, st.st_size)


def _valid_listing(model_id: str, entries: list[tuple[str, Path]]) -> list[tuple[str, Path]]:
    """Drop ``.img`` entries whose contents are not acceptable for *model_id*."""
    if _FIRMWARE_EXT.get(model_id) != "img":
        return entries
    return [(v, p) for v, p in entries if _img_file_ok_cached(model_id, p)]


def _bundled_img_file(model_id: str) -> Path | None:
    """The provider's bundled ``.img`` for *model_id*, or None if absent or its
    contents are not acceptable for the model (e.g. a renamed image of another
    model)."""
    path = _PROVIDERS[model_id].firmware_image_file()
    if path is None:
        return None
    if not _img_file_ok_cached(model_id, path):
        logger.error("Bundled %s firmware %s failed validation; not using it", model_id, path.name)
        return None
    return path


def firmware_version_for(model_id: str | None) -> str | None:
    """Bundled firmware version for *model_id*, or None if the model has none."""
    if model_id is None or model_id not in _PROVIDERS:
        return None
    provider = _PROVIDERS[model_id]
    if _FIRMWARE_EXT[model_id] == "img":
        path = provider.firmware_image_file()
        if path is not None and not _img_file_ok_cached(model_id, path):
            return None  # the bundled file is refused, so it has no version to offer
    return provider.bundled_firmware_version()


def release_app_image_for(model_id: str | None) -> bytes | None:
    """OTA image bytes to stream for *model_id*, or None if the model has none."""
    if model_id is None or model_id not in _PROVIDERS:
        return None
    provider = _PROVIDERS[model_id]
    if _FIRMWARE_EXT[model_id] == "img":
        path = _bundled_img_file(model_id)
        return app_image_from_file(model_id, path) if path is not None else None
    return provider.release_app_image()


def release_file_for(model_id: str | None) -> Path | None:
    """The bundled full release artifact for *model_id* (what a USB flash writes:
    ESP32 merged ``.bin``, F7 ``.img``), or None if the model has none."""
    if model_id is None or model_id not in _PROVIDERS:
        return None
    provider = _PROVIDERS[model_id]
    if _FIRMWARE_EXT[model_id] == "img":
        return _bundled_img_file(model_id)
    return provider.merged_firmware_file()


def bundled_firmware_versions() -> dict[str, str | None]:
    """Map of every OTA-capable model_id -> its bundled firmware version."""
    return {model: provider.bundled_firmware_version() for model, provider in _PROVIDERS.items()}


def known_models() -> tuple[str, ...]:
    """The model_ids that have OTA firmware (and thus a downloadable artifact)."""
    return tuple(_PROVIDERS)


def firmware_ext(model_id: str | None) -> str | None:
    """Release-artifact extension for *model_id* (``"bin"`` / ``"img"``), or None."""
    return _FIRMWARE_EXT.get(model_id or "")


def artifact_name(model_id: str, version: str) -> str | None:
    """The release-artifact filename for *model_id* at *version*, or None.

    Mirrors the ``hokku-<model>-<version>.<ext>`` convention that ci-build.sh
    produces and that GitHub Releases carry."""
    ext = _FIRMWARE_EXT.get(model_id)
    return f"hokku-{model_id}-{version}.{ext}" if ext else None


def list_bundled_firmware(model_id: str | None) -> list[tuple[str, Path]]:
    """Every ``(version, path)`` bundled artifact for *model_id* across the
    standard bundled dirs (repo build output + package install dir).

    Unlike :func:`firmware_version_for` this is the full set, not just the
    highest — the FirmwareStore merges it with downloaded artifacts."""
    if model_id is None or model_id not in _PROVIDERS:
        return []
    provider = _PROVIDERS[model_id]
    out: list[tuple[str, Path]] = []
    for d in BUNDLED_FIRMWARE_DIRS:
        out.extend(provider.list_firmware_files(d))
    return _valid_listing(model_id, out)


def list_model_download_files(model_id: str | None, directory: Path) -> list[tuple[str, Path]]:
    """Every ``(version, path)`` artifact for *model_id* in a single *directory*.

    Used for the writable download dir, which is not one of the bundled dirs."""
    if model_id is None or model_id not in _PROVIDERS:
        return []
    provider = _PROVIDERS[model_id]
    return _valid_listing(model_id, provider.list_firmware_files(directory))


def app_image_from_file(model_id: str | None, path: Path) -> bytes | None:
    """The OTA-flashable image bytes for *model_id* read from the file at *path*
    (per-model: sliced ESP app for the S3 boards, verbatim for XR872), or None.

    XR872 bytes are validated after the read, so a file replaced since it was
    listed is refused rather than streamed to the wrong model."""
    if model_id is None or model_id not in _PROVIDERS:
        return None
    provider = _PROVIDERS[model_id]
    data = provider.app_image_from_file(path)
    if data and _FIRMWARE_EXT[model_id] == "img" and not _img_bytes_ok(model_id, data):
        logger.error("Refusing to serve %s as %s firmware: validation failed", path.name, model_id)
        return None
    return data


def validate_firmware_content(model_id: str | None, path: Path) -> bool:
    """True if the *contents* of *path* are a plausible firmware image for
    *model_id*, ignoring the filename/extension.

      * ESP32-S3 must parse as a valid app image; XR872 must carry the ``AWIH``
        bootloader-header magic, no target marker naming another model, and
        pass the model's own validator (the F13 requires its marker).

    Extension-agnostic on purpose so it can validate a ``*.tmp`` staging file
    before it is renamed into place."""
    if model_id is None or model_id not in _FIRMWARE_EXT:
        return False
    ext = _FIRMWARE_EXT[model_id]
    try:
        if ext == "img":
            return _img_bytes_ok(model_id, path.read_bytes())
        return bool(app_image_from_file(model_id, path))
    except OSError:
        return False


def validate_firmware_file(model_id: str | None, path: Path) -> bool:
    """True if the file at *path* is a plausible firmware image for *model_id* —
    both its extension (matches the model's artifact type) and its content
    (:func:`validate_firmware_content`)."""
    ext = _FIRMWARE_EXT.get(model_id or "")
    if ext is None or path.suffix.lstrip(".").lower() != ext:
        return False
    return validate_firmware_content(model_id, path)
