# SPDX-License-Identifier: GPL-3.0-or-later
"""Baked toolhead art: every head drawn, framed on its nozzle, and tied to the C++ table."""
import json
import re
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

from unit_art import build, head, kit  # noqa: E402

HEADS = build.HEADS
EXPECTED = {
    "stealthburner", "mini_stealthburner", "dragonburner", "a4t", "anthead", "jabberwocky",
    "bambu", "creality_k1", "creality_k2", "ender3", "xol", "snapmaker_u1", "flashforge_ad5", "flashforge_creator5", "elegoo_centauri", "artillery_m1", "qidi", "sovol_sv08", "medusahc", "sovol_zero", "anycubic_kobra_s1", "eva", "qidi_x3", "default", "creality_cr10", "eva3", "ratrig_vcore4", "prusa_mk4", "elegoo_neptune4", "sovol_sv06", "sovol_sv07", "sovol_m1d",
}


def _scene(h, tier="full"):
    scene = kit.Scene(kit.ART_CAMERA)
    h.draw_art(scene, tier)
    return scene


def test_generated_table_is_current():
    generated = build.generate_head_table(HEADS)
    assert generated == (REPO / "src/rendering/toolhead_art_gen.cpp").read_text()


def test_no_printer_states_a_toolhead_style_twice():
    def unique_style(pairs):
        assert [key for key, _ in pairs].count("toolhead_style") <= 1, dict(pairs).get("id")
        return dict(pairs)

    json.loads((REPO / "assets/config/printer_database.json").read_text(), object_pairs_hook=unique_style)


# Printed (DIY) heads take their owner's colors; every other head is a stock part in its real colors.
PRINTED_HEADS = {"stealthburner", "mini_stealthburner", "dragonburner", "a4t", "xol", "jabberwocky", "anthead", "medusahc", "eva", "eva3", "ratrig_vcore4"}


@pytest.mark.parametrize("h", [h for h in HEADS if h.id in PRINTED_HEADS], ids=lambda h: h.id)
def test_a_printed_head_ships_the_region_masks_it_paints_at_both_tiers(h):
    root = REPO / "assets/images/toolheads" / h.id
    manifest = json.loads((root / "manifest.json").read_text())
    on_disk = {f.name for f in root.glob("*_back_*.png")}
    listed = set()
    for tier in build.HEAD_TIER_HEIGHT:
        drawn = {f"back_{r}" for r in _scene(h, tier).regions("back")}
        regions = manifest["tiers"][tier].get("regions", {})
        assert drawn and sorted(regions) == sorted(drawn), tier
        for key, names in regions.items():
            assert names == {"color": f"{tier}_{key}.png", "shade": f"{tier}_{key}_shade.png"}
            listed |= set(names.values())
    # No mask from a region the drawing no longer paints is left behind.
    assert on_disk == listed


# Each printed head's regions, by the drawing's own color for the region's printed parts: None where the head paints
# no such region, "gray" where its parts are black or grey and carry no hue to compare.
PRINTED_REGION_COLORS = {
    "mini_stealthburner": (None, "BODY", None),
    "dragonburner": ("gray", "BODY", None),
    "a4t": ("gray", "GOLD", None),
    "xol": ("gray", "YELLOW", None),
    "jabberwocky": ("ORANGE", "gray", "BLUE"),
    "anthead": ("BODY", "gray", "gray"),
    "medusahc": ("COWL", "gray", "gray"),
}


