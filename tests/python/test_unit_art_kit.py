# SPDX-License-Identifier: GPL-3.0-or-later
"""The unit art kit: camera, spools tied to the app's values, baked layers."""
import subprocess
import dataclasses
import functools
import json
import math
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

from unit_art import build, kit, spool  # noqa: E402
from unit_art.units import ace_pro, ad5x_ifs, ams_ht, ams_lite, bmcu, box_turtle, cfs, claymore, elegoo_canvas, emu, htlf, mmx, night_owl, quattro_box, rail, three_ms, yammu  # noqa: E402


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


def _scene(tier, colors=None):
    scene = kit.Scene(kit.ART_CAMERA)
    ace_pro.UNIT.draw_art(scene, colors or ["#ff0000", "#00ff00", "#0000ff", "#ffffff"], tier)
    return scene


@pytest.mark.parametrize("unit", build.UNITS, ids=lambda u: u.id)
def test_every_unit_keeps_its_filament_tintable(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
    assert {i.lane for i in scene.items if i.lane is not None} == set(range(unit.lanes))
    assert "<text" not in scene.svg(100)


def _saturation(fill):
    r, g, b = kit.rgb(fill)
    return max(r, g, b) - min(r, g, b)


def test_generated_shell_table_is_current():
    generated = REPO / "src/generated/ams_unit_shells_gen.cpp"
    assert generated.read_text() == _all_units_table()


def test_manifest_lists_every_lane_mask(tmp_path):
    def fake_render(svg_text, width, png_path):
        assert "<svg" in svg_text
        png_path.write_bytes(b"png")

    build.bake_unit(ace_pro.UNIT, tmp_path, render=fake_render)
    manifest = json.loads((tmp_path / ace_pro.UNIT.id / "manifest.json").read_text())
    assert manifest["lanes"] == 4
    for tier in ("full", "thumb"):
        t = manifest["tiers"][tier]
        assert len(t["lanes"]) == 4
        for name in [t["back"], t["front"]] + [p for lane in t["lanes"] for p in lane.values()]:
            assert (tmp_path / ace_pro.UNIT.id / name).is_file()


# Selectors that stand in front of the spools draw none: the rails and the HTLF.
SPOOL_UNITS = [u for u in build.UNITS if u.carriage_step is None and u.id not in (htlf.UNIT.id, claymore.UNIT.id)]
# Cabinets taller than the shared frame grow it, so their spools draw smaller.
TALL_UNITS = [yammu.UNIT]


def test_a_variable_unit_bakes_one_set_per_lane_count(tmp_path):
    build.bake_unit(emu.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    root = tmp_path / emu.UNIT.id
    assert not (root / "manifest.json").exists()
    for lanes in emu.UNIT.lane_variants:
        manifest = json.loads((root / str(lanes) / "manifest.json").read_text())
        assert manifest["lanes"] == lanes
        for tier in ("full", "thumb"):
            t = manifest["tiers"][tier]
            assert len(t["lanes"]) == lanes
            for name in [t["back"], t["front"]] + [p for lane in t["lanes"] for p in lane.values()]:
                assert (root / str(lanes) / name).is_file()


FEEDERS = [bmcu.UNIT, mmx.UNIT, three_ms.UNIT, ad5x_ifs.UNIT, elegoo_canvas.UNIT]


def test_a_feeder_bakes_both_looks(tmp_path):
    build.bake_unit(mmx.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    root = tmp_path / mmx.UNIT.id
    for sub in (root, root / "stubs"):
        assert json.loads((sub / "manifest.json").read_text())["lanes"] == mmx.UNIT.lanes
        assert (sub / "full_lane3.png").is_file()


def test_a_unit_without_a_stub_look_bakes_only_its_own_art(tmp_path):
    build.bake_unit(ace_pro.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    assert not (tmp_path / ace_pro.UNIT.id / "stubs").exists()


RAILS = [rail.ERCF, rail.TRADRACK]


def _rail_scene(unit, gates, tier="full"):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * gates, tier)
    return scene


def test_the_carriage_bakes_to_its_own_layer_and_only_rails_have_one(tmp_path):
    build.bake_unit(rail.ERCF, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    build.bake_unit(ace_pro.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    manifest = json.loads((tmp_path / rail.ERCF.id / "6" / "manifest.json").read_text())
    for tier in ("full", "thumb"):
        assert (tmp_path / rail.ERCF.id / "6" / manifest["tiers"][tier]["carriage"]).is_file()
    ace = json.loads((tmp_path / ace_pro.UNIT.id / "manifest.json").read_text())
    assert "carriage" not in ace["tiers"]["full"]


def test_a_rails_face_art_bakes_a_body_and_a_carriage_per_gate_count(tmp_path):
    build.bake_unit(rail.TRADRACK, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    for gates in rail.TRADRACK.lane_variants:
        assert sorted(f.name for f in (tmp_path / rail.TRADRACK.id / "face" / str(gates)).iterdir()) == ["body.png", "carriage.png"]
    build.bake_unit(ace_pro.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    assert not (tmp_path / ace_pro.UNIT.id / "face").exists()


def test_a_unit_without_a_combiner_stops_the_table():
    unit = dataclasses.replace(ace_pro.UNIT, tray=dataclasses.replace(ace_pro.UNIT.tray, combiner=None))
    with pytest.raises(ValueError, match="ask Preston"):
        build.generate_shell_table([unit])


def _art_scene(unit, lanes=None):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * (lanes or unit.lanes), "full")
    return scene


def _inside_cylinder(g, x, y, radius):
    """Whether (x, y), in shares of the drawing's width, lies on the lane's spool cylinder."""
    det = g.ey[0] * g.ez[1] - g.ey[1] * g.ez[0]

    def q(px, py):
        return ((px * g.ez[1] - py * g.ez[0]) / det, (g.ey[0] * py - g.ey[1] * px) / det)

    p = q(x - g.far[0], y - g.far[1])
    d = q(g.near[0] - g.far[0], g.near[1] - g.far[1])
    t = max(0.0, min(1.0, (p[0] * d[0] + p[1] * d[1]) / (d[0] ** 2 + d[1] ** 2)))
    return math.hypot(p[0] - t * d[0], p[1] - t * d[1]) <= radius


@pytest.mark.parametrize("unit", [u for u in SPOOL_UNITS if u.id in ("ace_pro", "box_turtle", "ams_2_pro", "qidi_box", "cfs")], ids=lambda u: u.id)
def test_every_lane_records_its_spool_and_outlet(unit):
    scene = _art_scene(unit)
    geoms = build.art_lane_geometry(scene, unit.lanes)
    assert len(geoms) == unit.lanes
    vx, vy, vw, vh = scene._viewbox()
    for lane, g in enumerate(geoms):
        # Wound filament sits between the core and the flange's rim.
        assert 0 < g.core < g.wound < 1
        # Every point of the lane's filament lies on its spool's cylinder.
        for item in scene.items:
            if item.lane != lane:
                continue
            for px, py in item.points:
                assert _inside_cylinder(g, (px - vx) / vw, (py - vy) / vw, 1.0001)
        # The outlet lies in the frame, below the spool's top.
        assert 0 <= g.outlet[0] <= 1
        assert g.box[1] < g.outlet[1] <= vh / vw
        # Lanes run left to right.
        if lane:
            assert geoms[lane - 1].box[0] < g.box[0]


def test_each_lane_bakes_its_spool_stack_and_full_tier_glow(tmp_path):
    def fake_render(svg_text, width, png_path):
        png_path.write_bytes(b"png")

    build.bake_unit(box_turtle.UNIT, tmp_path, render=fake_render)
    manifest = json.loads((tmp_path / "box_turtle" / "4" / "manifest.json").read_text())
    for tier in ("full", "thumb"):
        for lane, names in enumerate(manifest["tiers"][tier]["lanes"]):
            assert names["body"] == f"{tier}_lane{lane}_body.png"
            assert (tmp_path / "box_turtle" / "4" / names["body"]).is_file()
    for lane, names in enumerate(manifest["tiers"]["full"]["lanes"]):
        assert names["glow"] == f"full_lane{lane}_glow.png"
        # Its stacks hold nothing but spools, so a dim recolors the stack itself.
        assert "silhouette" not in names
    assert all("glow" not in n for n in manifest["tiers"]["thumb"]["lanes"])


def test_a_turning_spool_bakes_a_face_per_lane_and_one_set_of_vents(tmp_path):
    def fake_render(svg_text, width, png_path):
        png_path.write_bytes(b"png")

    build.bake_unit(ace_pro.UNIT, tmp_path, render=fake_render)
    manifest = json.loads((tmp_path / ace_pro.UNIT.id / "manifest.json").read_text())
    full, thumb = manifest["tiers"]["full"], manifest["tiers"]["thumb"]
    assert all("face" in lane for lane in full["lanes"])
    assert (full["vents"], full["vents_lit"]) == ("full_vents.png", "full_vents_lit.png")
    assert not any("face" in lane for lane in thumb["lanes"]) and "vents" not in thumb


def _ace_scene():
    scene = kit.Scene(kit.ART_CAMERA)
    ace_pro.UNIT.draw_art(scene, ["#ffffff"] * 4, "full")
    return scene


BOX_TURTLES = [box_turtle.UNIT, box_turtle.ENCLOSED]
# The green corner blocks and trays stand behind the spools, and the enclosure's rear posts.
BOX_TURTLE_MASKS = {
    box_turtle.UNIT.id: ("back_panels", "front_main", "front_accent", "front_panels"),
    box_turtle.ENCLOSED.id: ("back_main", "back_panels", "front_main", "front_accent", "front_panels"),
}


@pytest.mark.parametrize("unit", BOX_TURTLES, ids=lambda u: u.id)
def test_the_box_turtle_ships_its_color_region_masks_at_both_tiers(unit):
    for root, lanes in build.art_dirs(unit, REPO / "assets/images/units"):
        manifest = json.loads((root / "manifest.json").read_text())
        on_disk = {f.name for f in root.glob("*.png") if any(f"_{r}" in f.name for r in kit.UNIT_COLOR_REGIONS)}
        listed = set()
        for tier in ("full", "thumb"):
            regions = manifest["tiers"][tier].get("regions", {})
            assert sorted(regions) == sorted(BOX_TURTLE_MASKS[unit.id]), (lanes, tier)
            listed |= {name for names in regions.values() for name in names.values()}
            for key, names in regions.items():
                assert names == {"color": f"{tier}_{key}.png", "shade": f"{tier}_{key}_shade.png"}
                for name in names.values():
                    assert (root / name).stat().st_size > 0, (lanes, name)
        # No mask from a region the drawing no longer bakes is left behind.
        assert on_disk == listed, lanes


def _alpha_at(svg_text, tmp_path, points):
    from PIL import Image

    png = tmp_path / "mask.png"
    build.rsvg_render(svg_text, 100, png)
    with Image.open(png) as im:
        im = im.convert("RGBA")
        return [im.getpixel((round(x * im.width), round(y * im.height)))[3] for x, y in points]


def _tri(scene, fill):
    scene.poly([(0, 0, 0), (1, 0, 0), (1, 0, 1)], fill)


PRINTED_UNITS = [night_owl.UNIT, quattro_box.UNIT]


@pytest.mark.parametrize("unit", PRINTED_UNITS, ids=lambda u: u.id)
def test_a_printed_unit_ships_the_region_masks_its_drawing_paints(unit):
    root = REPO / "assets/images/units" / unit.id
    manifest = json.loads((root / "manifest.json").read_text())
    on_disk = {f.name for f in root.glob("*.png") if any(f"_{r}" in f.name for r in kit.UNIT_COLOR_REGIONS)}
    listed = set()
    for tier in ("full", "thumb"):
        scene = kit.Scene(kit.ART_CAMERA)
        unit.draw_art(scene, ["#ffffff"] * unit.lanes, tier)
        drawn = {f"{d}_{r}" for d in kit.UNIT_COLOR_DEPTHS for r in scene.regions(d)}
        regions = manifest["tiers"][tier].get("regions", {})
        assert drawn and sorted(regions) == sorted(drawn), tier
        listed |= {name for names in regions.values() for name in names.values()}
    assert on_disk == listed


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


