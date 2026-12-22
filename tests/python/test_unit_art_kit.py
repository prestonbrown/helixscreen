# SPDX-License-Identifier: GPL-3.0-or-later
"""The unit art kit: camera, spools tied to the app's values, baked layers."""
import dataclasses
import functools
import json
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

from unit_art import build, kit, spool  # noqa: E402
from unit_art.units import ace_pro, box_turtle, emu, mmx, night_owl, quattro_box, rail  # noqa: E402


@functools.cache
def _all_units_table():
    """The shell table of every unit, drawn once for the cases that read it."""
    return build.generate_shell_table(build.UNITS)


def test_spool_constants_match_cpp():
    c = spool.spool_constants(REPO)
    assert c["flange_lift"] == 60
    assert c["flange_drop"] == 40
    assert c["hub_radius"] == pytest.approx(0.10)
    assert c["slot_inner"] == pytest.approx(0.165)
    assert c["slot_outer"] == pytest.approx(0.335)
    assert c["slot_half_width"] == pytest.approx(0.05)
    assert c["dot_pitch"] == pytest.approx(0.03)
    assert c["flange_radius"] == pytest.approx(0.42)


def test_generated_shell_table_is_current():
    generated = REPO / "src/generated/ams_unit_shells_gen.cpp"
    assert generated.read_text() == _all_units_table()


def _png_names(node):
    if isinstance(node, dict):
        node = list(node.values())
    if isinstance(node, list):
        return [name for child in node for name in _png_names(child)]
    return [node] if isinstance(node, str) and node.endswith(".png") else []


def test_every_unit_keeps_its_filament_tintable():
    for unit in build.UNITS:
        scene = kit.Scene(kit.ART_CAMERA)
        unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
        assert {i.lane for i in scene.items if i.lane is not None} == set(range(unit.lanes)), unit.id
        assert "<text" not in scene.svg(100), unit.id


def test_each_kind_of_unit_bakes_every_file_the_app_asks_for(tmp_path):
    def stand_in(svg_text, width, png_path):
        assert "<svg" in svg_text
        png_path.write_bytes(b"png")

    # Plain, glowing, per-lane-count, with stubs, and the two rails.
    for unit in (ace_pro.UNIT, box_turtle.UNIT, emu.UNIT, mmx.UNIT, rail.ERCF, rail.TRADRACK):
        build.bake_unit(unit, tmp_path, render=stand_in)
        root = tmp_path / unit.id
        for folder, lanes in build.art_dirs(unit, tmp_path):
            manifest = json.loads((folder / "manifest.json").read_text())
            assert manifest["lanes"] == lanes, folder
            full, thumb = manifest["tiers"]["full"], manifest["tiers"]["thumb"]
            for tier in (full, thumb):
                assert len(tier["lanes"]) == lanes, folder
                for name in _png_names(tier):
                    assert (folder / name).is_file(), (folder, name)
            assert ("carriage" in full) == (unit.carriage_step is not None), unit.id
        assert (root / "stubs" / "manifest.json").exists() == (unit is mmx.UNIT), unit.id

    # A rail's face art, and a turning spool's faces and vents.
    for gates in rail.TRADRACK.lane_variants:
        face = tmp_path / rail.TRADRACK.id / "face" / str(gates)
        assert sorted(f.name for f in face.iterdir()) == ["body.png", "carriage.png"]
    ace = json.loads((tmp_path / ace_pro.UNIT.id / "manifest.json").read_text())["tiers"]
    assert all("face" in lane for lane in ace["full"]["lanes"])
    assert (ace["full"]["vents"], ace["full"]["vents_lit"]) == ("full_vents.png", "full_vents_lit.png")
    turtle = json.loads((tmp_path / "box_turtle" / "4" / "manifest.json").read_text())["tiers"]
    assert all("glow" in lane for lane in turtle["full"]["lanes"])


def test_a_unit_without_a_combiner_stops_the_table():
    unit = dataclasses.replace(ace_pro.UNIT, tray=dataclasses.replace(ace_pro.UNIT.tray, combiner=None))
    with pytest.raises(ValueError, match="ask Preston"):
        build.generate_shell_table([unit])


def test_every_unit_with_printed_parts_ships_its_region_masks_at_both_tiers():
    units = [box_turtle.UNIT, box_turtle.ENCLOSED, night_owl.UNIT, quattro_box.UNIT]
    for unit in units:
        for root, lanes in build.art_dirs(unit, REPO / "assets/images/units"):
            manifest = json.loads((root / "manifest.json").read_text())
            on_disk = {f.name for f in root.glob("*.png")
                       if any(f"_{r}" in f.name for r in kit.UNIT_COLOR_REGIONS)}
            listed = set()
            for tier in ("full", "thumb"):
                where = (unit.id, lanes, tier)
                scene = kit.Scene(kit.ART_CAMERA)
                unit.draw_art(scene, ["#ffffff"] * lanes, tier)
                drawn = {f"{d}_{r}" for d in kit.UNIT_COLOR_DEPTHS for r in scene.regions(d)}
                regions = manifest["tiers"][tier].get("regions", {})
                assert drawn and sorted(regions) == sorted(drawn), where
                for key, names in regions.items():
                    assert names == {"color": f"{tier}_{key}.png", "shade": f"{tier}_{key}_shade.png"}
                    for name in names.values():
                        listed.add(name)
                        assert (root / name).stat().st_size > 0, (where, name)
            # No mask from a region the drawing no longer bakes is left behind.
            assert on_disk == listed, (unit.id, lanes)


def _region_layers():
    """Every baked layer that carries color region masks: (base PNG, {region: (mask PNG, shade PNG)})."""
    out = []
    for manifest in sorted((REPO / "assets/images").glob("**/manifest.json")):
        m = json.loads(manifest.read_text())
        for tier, t in m["tiers"].items():
            by_depth = {}
            for key, names in t.get("regions", {}).items():
                depth, region = key.split("_", 1)
                by_depth.setdefault(depth, {})[region] = (manifest.parent / names["color"], manifest.parent / names["shade"])
            for depth, regions in by_depth.items():
                base = manifest.parent / (t["back"] if "lanes" not in m and depth == "back" else t[depth])
                out.append(pytest.param(base, regions, id=f"{manifest.parent.relative_to(REPO / 'assets/images')}-{tier}-{depth}"))
    return out


def _alpha(path):
    from PIL import Image

    with Image.open(path) as im:
        return list(im.convert("RGBA").getchannel("A").tobytes())


@pytest.mark.parametrize("base, regions", _region_layers())
def test_each_pixel_belongs_to_one_color_region(base, regions):
    """Two fills laid over one pixel would mix: a pixel two regions share goes to one of them."""
    masks = [_alpha(color) for color, _ in regions.values()]
    for name, (_, shade) in regions.items():
        assert len(_alpha(shade)) == len(masks[0]), name
    shared = sum(1 for values in zip(*masks) if sum(1 for v in values if v) > 1)
    assert shared == 0


@pytest.mark.parametrize("base, regions", _region_layers())
def test_a_pixel_a_region_owns_takes_none_of_the_baked_color_under_a_far_pick(base, regions):
    """Every region filled near black, the way the runtime fills it (baked_art_recolor: the color mixed toward the
    pick by the mask, then toward black by the shade, the drawing's alpha kept): a pixel a region owns, outline
    pixels included, shows the pick and its shading, never a line of the part's baked color."""
    import colorsys

    from PIL import Image

    with Image.open(base) as im:
        raw = im.convert("RGBA").tobytes()
        width = im.width
    px = [tuple(raw[i:i + 4]) for i in range(0, len(raw), 4)]
    fills = [(_alpha(color), _alpha(shade)) for color, shade in regions.values()]
    pick = (0x1C, 0x1C, 0x1C)

    def mix(rgb, target, a):
        return tuple((x * (255 - a) + t * a + 127) // 255 for x, t in zip(rgb, target))

    kept = []
    for i, p in enumerate(px):
        if p[3] == 0 or max(mask[i] for mask, _ in fills) < 128:
            continue
        rgb = p[:3]
        for mask, shade in fills:
            rgb = mix(mix(rgb, pick, mask[i]), (0, 0, 0), shade[i])
        _, lightness, saturation = colorsys.rgb_to_hls(*(c / 255 for c in rgb))
        # The pick and its shading are gray; any hue left is the baked color showing through.
        if saturation >= 0.3 and lightness > 0.08:
            kept.append((i % width, i // width, p[3], rgb))
    assert not kept, kept[:5]
