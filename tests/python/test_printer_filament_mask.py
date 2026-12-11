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
            assert mask.height <= 300
            assert abs(mask.width * source.height - mask.height * source.width) <= source.width + source.height
            for point, lane in [
                ((480, 260), 1),  # top front
                ((480, 600), 2),  # bottom front
                ((655, 585), 3),  # bottom rear
                ((660, 280), 4),  # top rear
            ]:
                label, shade, _, coverage = mask.getpixel((point[0] * mask.width // source.width, point[1] * mask.height // source.height))
                assert label == lane
                assert shade > 0
                assert coverage == 255
            assert mask.getpixel((300 * mask.width // 741, 400 * mask.height // 800)) == (0, 0, 0, 0)  # printer hardware
            assert mask.getchannel("R").getextrema() == (0, 4)


def test_empty_rear_spool_silhouette_does_not_remove_loaded_front_spool():
    with Image.open(ROOT / "assets/images/printer_filament/flashforge-adventurer-5x.png") as mask:
        assert mask.getpixel((700 * mask.width // 741, 600 * mask.height // 800))[2] == 3  # rear flange disappears when empty
        assert mask.getpixel((480 * mask.width // 741, 600 * mask.height // 800))[2] == 0  # foreground black spool is retained
        assert mask.getchannel("B").getextrema() == (0, 3)


def test_neutral_shading_keeps_white_spools_light_in_all_lanes():
    from statistics import median

    with Image.open(ROOT / "assets/images/printer_filament/flashforge-adventurer-5x.png") as mask:
        pixels = list(mask.getdata())
        for lane in range(1, 5):
            shades = [g for r, g, b, a in pixels if r == lane and a == 255]
            assert 175 <= median(shades) <= 215
