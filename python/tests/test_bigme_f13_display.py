"""Bigme F13 raster: byte layout, the half seam, and orientation from server to bytes.

The layout below is written down from the F13 format description (two 600-pixel
halves, all left rows then all right rows, high nibble = even pixel), not taken
from the packer under test. The orientation tests render asymmetric test cards
through the production renderer, so a wrong rotation direction, a mirror or a
swapped half shows up as a wrong ink at a specific byte.
"""

from __future__ import annotations

from io import BytesIO

import numpy as np
import pytest
from PIL import Image

from hokku.screens.bigme_f13 import BigmeF13Display
from hokku.screens.registry import DISPLAY_REGISTRY
from hokku.webserver.dither_streaming_numba import NumbaStreamingDither
from hokku.webserver.image_abc import preview_png_from_panel_bytes
from hokku.webserver.image_renderer import ImageRenderer
from hokku.webserver.orientation import Orientation
from hokku.webserver.presets import PRESET_IMAGE_CONFIGS

_F13 = DISPLAY_REGISTRY["bigme_f13"]

# Palette indices, and the controller nibble each must be sent as.
BLACK, WHITE, YELLOW, RED, BLUE, GREEN = range(6)
NIBBLE = {BLACK: 0x0, WHITE: 0x1, YELLOW: 0x2, RED: 0x3, BLUE: 0x5, GREEN: 0x6}

HALF_W = 600
HALF_BYTES = 480_000
ROW_BYTES = 300


def _locate(row: int, col: int) -> tuple[int, bool]:
    """(byte offset, is high nibble) of panel-memory pixel (row, col)."""
    half, x = divmod(col, HALF_W)
    return half * HALF_BYTES + row * ROW_BYTES + x // 2, x % 2 == 0


def _ink_at(raw: bytes, row: int, col: int) -> int:
    offset, high = _locate(row, col)
    nibble = raw[offset] >> 4 if high else raw[offset] & 0x0F
    return next(i for i, n in NIBBLE.items() if n == nibble)


def test_registered_with_f13_geometry_and_no_borrowed_calibration():
    assert isinstance(_F13, BigmeF13Display)
    assert (_F13.panel_w, _F13.panel_h, _F13.total_bytes) == (1200, 1600, 960_000)
    assert (_F13.visual_w, _F13.visual_h) == (1600, 1200)
    assert _F13.panel_rotated
    # The Huessen anchor and correction LUT were measured on Huessen glass.
    assert _F13.drc_anchor_l is None
    assert _F13.correction_lut_path is None


def test_known_byte_vectors_across_corners_and_seam():
    idx = np.full((1600, 1200), WHITE, dtype=np.uint8)
    idx[0, 0] = RED  # top-left, high nibble of byte 0
    idx[0, 1] = YELLOW  # its odd neighbour, low nibble
    idx[0, 599] = BLUE  # last pixel of the left half
    idx[0, 600] = GREEN  # first pixel of the right half
    idx[1, 0] = BLACK  # second row starts 300 bytes in
    idx[1599, 599] = GREEN  # last byte of the left half
    idx[1599, 1199] = YELLOW  # last byte of the frame

    raw = _F13.indices_to_panel_bytes(idx)

    expected = bytearray(b"\x11" * 960_000)
    expected[0] = 0x32
    expected[299] = 0x15
    expected[480_000] = 0x61
    expected[300] = 0x01
    expected[479_999] = 0x16
    expected[959_999] = 0x12
    assert raw == bytes(expected)
    np.testing.assert_array_equal(_F13.panel_bytes_to_indices(raw), idx)


def test_random_raster_round_trips():
    rng = np.random.default_rng(13)
    idx = rng.integers(0, 6, size=(1600, 1200), dtype=np.uint8)
    np.testing.assert_array_equal(
        _F13.panel_bytes_to_indices(_F13.indices_to_panel_bytes(idx)), idx
    )


@pytest.mark.parametrize("nibble", [0x4, 0x7, 0xF])
def test_unpack_rejects_undefined_ink_at_the_seam(nibble: int):
    raw = bytearray(b"\x11" * 960_000)
    raw[HALF_BYTES] = (nibble << 4) | 0x1
    with pytest.raises(ValueError):
        _F13.panel_bytes_to_indices(bytes(raw))


def _test_card(h: int, w: int, *, seam_rows: bool) -> np.ndarray:
    """Visible-orientation card: four distinct corner inks, all six inks, seam marks.

    Distinct corner inks make every rotation and mirror distinguishable. The
    seam marks are adjacent pixel pairs straddling the line that becomes the
    panel's half boundary (memory columns 599/600).
    """
    card = np.full((h, w), WHITE, dtype=np.uint8)
    card[:64, :64] = RED
    card[:64, -64:] = YELLOW
    card[-64:, :64] = BLUE
    card[-64:, -64:] = GREEN
    card[0, 0], card[0, -1], card[-1, 0], card[-1, -1] = BLACK, BLUE, YELLOW, RED
    for i in range(6):  # all six inks, off-centre so the strip is asymmetric too
        card[100:140, 200 + 50 * i : 240 + 50 * i] = i
    for k, c in enumerate(range(300, 340, 2)):
        a, b = (BLACK, BLUE) if k % 2 == 0 else (RED, GREEN)
        if seam_rows:
            card[599, c], card[600, c] = a, b
        else:
            card[c, 599], card[c, 600] = a, b
    return card


def _card_png(card: np.ndarray) -> Image.Image:
    rgb = np.rint(_F13.palette_measured_rgb).clip(0, 255).astype(np.uint8)[card]
    return Image.fromarray(rgb, "RGB")


@pytest.fixture(scope="module")
def renderer() -> ImageRenderer:
    return ImageRenderer(NumbaStreamingDither(_F13), display=_F13)


def _render(renderer: ImageRenderer, card: np.ndarray, orientation: Orientation) -> bytes:
    return renderer.render_panel_bytes(
        _card_png(card), PRESET_IMAGE_CONFIGS["calibration_raw"], orientation
    )


def _decode_png(png: bytes) -> np.ndarray:
    with Image.open(BytesIO(png)) as im:
        return np.asarray(im.convert("RGB"))


def test_portrait_is_panel_memory_unrotated(renderer: ImageRenderer):
    card = _test_card(1600, 1200, seam_rows=False)
    raw = _render(renderer, card, Orientation.PORTRAIT)

    np.testing.assert_array_equal(_F13.panel_bytes_to_indices(raw), card)
    # Visible top-left is memory (0, 0); the visible seam pair is split across
    # the two halves exactly at the boundary.
    assert raw[0] >> 4 == NIBBLE[BLACK]
    assert _ink_at(raw, 0, 1199) == BLUE
    assert _ink_at(raw, 1599, 0) == YELLOW
    assert _ink_at(raw, 300, 599) == BLACK
    assert _ink_at(raw, 300, 600) == BLUE
    assert raw[HALF_BYTES + 300 * ROW_BYTES] >> 4 == NIBBLE[BLUE]
    np.testing.assert_array_equal(
        _decode_png(preview_png_from_panel_bytes(raw, Orientation.PORTRAIT, _F13)),
        _F13.palette_preview_rgb[card],
    )


def test_landscape_is_rotated_clockwise_into_portrait_memory(renderer: ImageRenderer):
    """Hokku firmware convention: the landscape top goes to portrait memory column 1199.

    The third-party stock notes rotate counterclockwise instead, which would put
    the visible top-left at memory (1599, 0). Landscape conventions differ by
    180°, so this pins which physical edge is up for a frame on Hokku firmware.
    """
    card = _test_card(1200, 1600, seam_rows=True)
    raw = _render(renderer, card, Orientation.LANDSCAPE)

    memory = _F13.panel_bytes_to_indices(raw)
    np.testing.assert_array_equal(memory, np.rot90(card, k=-1))
    # Corners: visible (r, c) lands at memory (c, 1199 - r).
    assert _ink_at(raw, 0, 1199) == BLACK  # visible top-left
    assert _ink_at(raw, 1599, 1199) == BLUE  # visible top-right
    assert _ink_at(raw, 0, 0) == YELLOW  # visible bottom-left
    assert _ink_at(raw, 1599, 0) == RED  # visible bottom-right
    # The visible top-left is the last byte of row 0 in the RIGHT half.
    assert raw[HALF_BYTES + ROW_BYTES - 1] & 0x0F == NIBBLE[BLACK]
    # Visible rows 599/600 straddle the seam: row 599 opens the right half,
    # row 600 closes the left half.
    assert _ink_at(raw, 300, 600) == BLACK
    assert _ink_at(raw, 300, 599) == BLUE
    assert _ink_at(raw, 302, 600) == RED
    assert _ink_at(raw, 302, 599) == GREEN


def test_landscape_server_preview_is_upright(renderer: ImageRenderer):
    card = _test_card(1200, 1600, seam_rows=True)
    raw = _render(renderer, card, Orientation.LANDSCAPE)
    from_bytes = _decode_png(preview_png_from_panel_bytes(raw, Orientation.LANDSCAPE, _F13))
    np.testing.assert_array_equal(from_bytes, _F13.palette_preview_rgb[card])

    preview = _decode_png(
        renderer.render_preview_png(
            _card_png(card), PRESET_IMAGE_CONFIGS["calibration_raw"], Orientation.LANDSCAPE
        )
    )
    assert preview.shape == (600, 800, 3)
    corners = {
        (16, 16): RED,
        (16, 783): YELLOW,
        (583, 16): BLUE,
        (583, 783): GREEN,
    }
    for (y, x), ink in corners.items():
        np.testing.assert_array_equal(preview[y, x], _F13.palette_preview_rgb[ink], f"{(y, x)}")
