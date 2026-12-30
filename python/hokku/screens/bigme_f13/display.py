"""The F13 uses the Huessen 1200×1600 raster, not its panel calibration.

Transmit all left half-rows before all right half-rows, high nibble first.
The seam is between columns 599 and 600. Like other Hokku frames, landscape
rotates clockwise into portrait memory, opposite the stock convention.
"""

from __future__ import annotations

from pathlib import Path

from hokku.screens.huessen_epf1301.display import HuessenEpf1301Display


class BigmeF13Display(HuessenEpf1301Display):
    model_id = "bigme_f13"

    # Huessen glass measurements do not apply to this panel.
    drc_anchor_l: tuple[float, float] | None = None
    correction_lut_path: Path | None = None
