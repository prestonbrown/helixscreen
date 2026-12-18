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
    "bambu", "creality_k1", "creality_k2", "ender3", "xol", "snapmaker_u1", "flashforge_ad5", "flashforge_creator5", "elegoo_centauri", "artillery_m1", "qidi", "sovol_sv08", "medusahc", "sovol_zero", "anycubic_kobra_s1", "eva", "qidi_x3", "default",
}


def _scene(h, tier="full"):
    scene = kit.Scene(kit.ART_CAMERA)
    h.draw_art(scene, tier)
    return scene


def test_all_eleven_heads_are_baked():
    assert {h.id for h in HEADS} == EXPECTED


@pytest.mark.parametrize("h", HEADS, ids=lambda h: h.id)
def test_style_is_an_enum_value(h):
    assert re.search(rf"\b{h.style}\b", (REPO / "include/toolhead_style.h").read_text())


@pytest.mark.parametrize("h", HEADS, ids=lambda h: h.id)
def test_drawn_with_the_shared_camera_and_one_tinted_nozzle(h):
    scene = _scene(h)
    assert scene.camera is kit.ART_CAMERA
    tinted = [i for i in scene.items if i.lane is not None]
    assert tinted and all(i.lane == 0 and i.layer == "back" for i in tinted)
    assert {i.layer for i in scene.items} == {"back"}


@pytest.mark.parametrize("h", HEADS, ids=lambda h: h.id)
def test_nozzle_tip_sits_near_the_bottom_of_the_frame(h):
    # The shell's front lip stands nearer the camera than the tip, so it can draw a little lower.
    frame = head.head_frame(_scene(h), h.tip)
    assert 0.82 < frame.tip_y <= 1.0


@pytest.mark.parametrize("h", HEADS, ids=lambda h: h.id)
def test_small_tier_drops_detail(h):
    assert len(_scene(h, "path").items) < len(_scene(h, "full").items)


def test_frame_reports_tip_column_inside_the_image():
    for h in HEADS:
        frame = head.head_frame(_scene(h), h.tip)
        assert 0.0 < frame.tip_x < 1.0
        assert 0.3 < frame.aspect < 2.2


def test_bake_writes_each_tier_at_its_height(tmp_path):
    rendered = []

    def render(svg, width, path):
        rendered.append((path.name, width))
        path.write_bytes(b"png")

    h = HEADS[0]
    build.bake_head(h, tmp_path, render=render)
    manifest = json.loads((tmp_path / h.id / "manifest.json").read_text())
    assert set(manifest["tiers"]) == set(build.HEAD_TIER_HEIGHT)
    for tier, height in build.HEAD_TIER_HEIGHT.items():
        t = manifest["tiers"][tier]
        assert t["height"] == height
        assert t["width"] == round(height * manifest["aspect"])
        for name in (t["back"], t["tint"], t["shade"]):
            assert (tmp_path / h.id / name).exists()


def test_generated_table_is_current():
    generated = build.generate_head_table(HEADS)
    assert generated == (REPO / "src/rendering/toolhead_art_gen.cpp").read_text()


def test_no_printer_states_a_toolhead_style_twice():
    def unique_style(pairs):
        assert [key for key, _ in pairs].count("toolhead_style") <= 1, dict(pairs).get("id")
        return dict(pairs)

    json.loads((REPO / "assets/config/printer_database.json").read_text(), object_pairs_hook=unique_style)


# Printed (DIY) heads take their owner's colors; every other head is a stock part in its real colors.
PRINTED_HEADS = {"stealthburner", "mini_stealthburner", "dragonburner", "a4t", "xol", "jabberwocky", "anthead", "medusahc", "eva"}


@pytest.mark.parametrize("h", HEADS, ids=lambda h: h.id)
def test_only_a_printed_head_paints_color_regions(h):
    for tier in build.HEAD_TIER_HEIGHT:
        painted = _scene(h, tier).color_regions() != 0
        assert painted == (h.id in PRINTED_HEADS), tier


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


def test_the_stealthburner_regions_follow_voron_colors():
    """Main is the primary color (the rear cowl), accent the [a] front shell; no panels."""
    from unit_art.heads import stealthburner

    main, accent, panels = _scene(stealthburner.HEAD).region_bases()
    assert kit.same_hue(accent, stealthburner.BODY)
    # The cowl is near black: gray carries no hue to compare, so its lightness tells it apart.
    assert main is not None and max(kit.rgb(main)) < 0x60
    assert panels is None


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


@pytest.mark.parametrize("hid", sorted(PRINTED_REGION_COLORS))
def test_a_printed_heads_regions_follow_its_printed_colors(hid):
    import importlib

    module = importlib.import_module(f"unit_art.heads.{hid}")
    bases = _scene(module.HEAD).region_bases()
    for region, base, expected in zip(kit.UNIT_COLOR_REGIONS, bases, PRINTED_REGION_COLORS[hid]):
        if expected is None:
            assert base is None, region
        elif expected == "gray":
            assert base is not None and kit._hue_sat(base)[1] < kit.REGION_GRAY_SATURATION, (region, base)
        else:
            assert base is not None and kit._hue_sat(base)[1] >= kit.REGION_GRAY_SATURATION, (region, base)
            assert kit.same_hue(base, getattr(module, expected)), (region, base)


def test_the_head_table_records_a_printed_heads_regions_and_leaves_a_stock_heads_alone():
    from unit_art.heads import bambu, stealthburner

    table = build.generate_head_table([stealthburner.HEAD, bambu.HEAD])

    def row(hid):
        return next(line for line in table.splitlines() if f'"{hid}"' in line)

    bits, bases = build.head_color_regions(stealthburner.HEAD)
    assert bits == kit.unit_color_mask_bit("back", "main") | kit.unit_color_mask_bit("back", "accent")
    assert row("stealthburner").rstrip().endswith(f"0x{bits:02x}, {build.region_defaults(bases)}}},")
    assert row("bambu").rstrip().endswith("f},")


def test_a_head_whose_tiers_paint_different_regions_is_refused():
    def draw(scene, tier):
        with scene.painted("main" if tier == "full" else "accent"):
            scene.poly([(0, 0, 0), (1, 0, 0), (1, 0, 1)], "#336699")

    with pytest.raises(ValueError):
        build.head_color_regions(head.HeadDef("odd", "STEALTHBURNER", draw, (0.0, 0.0, 0.0)))
