"""Display specification for the Bigme F13 (13.3" E Ink Spectra 6 panel).

Panel geometry: 1200×1600 pixels, two physical 600×1600 halves, as Bigme
specifies for the F13. Colour depth: 6-colour Spectra 6, nibble-packed.

Wire format: byte-identical to the Huessen EPF1301, so this subclasses it for
the geometry, nibble map and packer. Bigme's own F13 format, as described by
third-party notes, sends each 600-byte row as two 300-byte blocks: every left
block (columns 0-599) first, then every right block (columns 600-1199). That is
480,000 + 480,000 bytes, high nibble = even (left) pixel, and black, white,
yellow, red, blue, green = ``0x0/0x1/0x2/0x3/0x5/0x6``. The packer is
inherited, but ``tests/test_bigme_f13_display.py`` pins the F13 byte layout on
its own, so a change to the Huessen packer cannot change F13 bytes without
failing those tests.

Orientation, as Hokku custom firmware sees it:

* The 960,000 bytes are portrait panel memory, 1200 wide by 1600 tall. Memory
  (row 0, column 0) is the top-left pixel with the frame standing in portrait,
  top edge up. The F13 board firmware maps this memory onto the controller's
  scan. If the glass needs a mirror or a 180° turn, the firmware applies it
  once, for both orientations, and the server never special-cases it.
* Landscape uses the shared pipeline: compose 1600×1200, then rotate 90°
  **clockwise** into portrait memory (``image_abc._prepare_canvas``). The
  landscape top row ends up in memory column 1199. In landscape, a frame
  running Hokku firmware therefore has its portrait-right edge on top.
* The third-party stock notes rotate landscape **counterclockwise**, which puts
  the portrait-left edge on top. The two landscape conventions differ by
  exactly 180°, and portrait is the same in both. Never fix a landscape mismatch
  with a 180° flip in the firmware driver: that also turns portrait upside down.
  This server produces only the Hokku layout, never stock-firmware rasters.
* The half seam sits between memory columns 599 and 600. In portrait it is
  vertical. In landscape it is the horizontal line between visible rows 599 and
  600.

Calibration: none yet. This panel has not been measured, so ``drc_anchor_l``
and ``correction_lut_path`` are cleared rather than inherited from the Huessen,
where both were measured on that glass. ``palette_measured_rgb`` keeps the
inherited table, which comes from a third-party generic Spectra 6 dataset and
was not measured on Huessen glass. Without an anchor, the DRC derives its range
from that table's black and white rows (see ``Display.drc_anchor_l``). Replace
both values with F13 measurements once there are some.
"""

from __future__ import annotations

from pathlib import Path

from hokku.screens.huessen_epf1301.display import HuessenEpf1301Display


class BigmeF13Display(HuessenEpf1301Display):
    model_id = "bigme_f13"

    # Huessen glass measurements do not apply to this panel.
    drc_anchor_l: tuple[float, float] | None = None
    correction_lut_path: Path | None = None
