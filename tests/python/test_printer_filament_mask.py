# SPDX-License-Identifier: GPL-3.0-or-later
"""The authored winding labels must match physical lane positions, not UI row order."""

from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[2]


def test_winding_mask_matches_source_and_physical_lane_order():
    images = ROOT / "assets/images"
    with Image.open(images / "printers/flashforge-adventurer-5x.png") as source:
        with Image.open(images / "printer_filament/flashforge-adventurer-5x.png") as mask:
            assert mask.mode == "RGBA"
            assert mask.size == source.size
            for point, lane in [
                ((480, 260), 1),  # top front
                ((480, 600), 2),  # bottom front
                ((655, 585), 3),  # bottom rear
                ((660, 280), 4),  # top rear
            ]:
                label, shade, _, coverage = mask.getpixel(point)
                assert label == lane
                assert shade > 0
                assert coverage == 255
            assert mask.getpixel((300, 400)) == (0, 0, 0, 0)  # printer hardware
            assert mask.getchannel("R").getextrema() == (0, 4)
