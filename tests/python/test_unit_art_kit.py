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


def test_camera_is_the_agreed_three_quarter():
    cam = kit.ART_CAMERA
    yaw, pitch = math.radians(27), math.radians(20)
    x, y = cam.project((1.0, 0.0, 0.0))
    assert x == pytest.approx(math.cos(yaw))
    assert y == pytest.approx(math.sin(yaw) * math.sin(pitch))
    assert cam.project((0.0, 0.0, 1.0))[1] == pytest.approx(-math.cos(pitch))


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


def test_spool_constants_fail_when_a_value_is_gone(tmp_path):
    with pytest.raises(KeyError):
        spool.spool_constants(tmp_path)


def _scene(tier, colors=None):
    scene = kit.Scene(kit.ART_CAMERA)
    ace_pro.UNIT.draw_art(scene, colors or ["#ff0000", "#00ff00", "#0000ff", "#ffffff"], tier)
    return scene


def test_thumb_has_no_air_holes():
    full = sum(1 for i in _scene("full").items if i.tag == "air_hole")
    thumb = sum(1 for i in _scene("thumb").items if i.tag == "air_hole")
    assert full > 100
    assert thumb == 0


def test_svg_has_no_text_elements():
    assert "<text" not in _scene("full").svg(100)


def test_lane_items_are_kept_apart_from_the_shell():
    scene = _scene("full")
    assert {i.lane for i in scene.items if i.lane is not None} == {0, 1, 2, 3}
    assert not [i for i in scene.items if i.lane is not None and i.layer == "front"]
    assert any(i.layer == "front" for i in scene.items)


def test_an_empty_lane_draws_no_filament():
    scene = _scene("full", ["#ff0000", "#00ff00", "#0000ff", None])
    assert not [i for i in scene.items if i.lane == 3]


@pytest.mark.parametrize("unit", build.UNITS, ids=lambda u: u.id)
def test_every_unit_keeps_its_filament_tintable(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
    assert {i.lane for i in scene.items if i.lane is not None} == set(range(unit.lanes))
    assert "<text" not in scene.svg(100)


def test_every_unit_is_baked_through_the_one_camera(tmp_path, monkeypatch):
    # Both tiers open their scene on the same camera; the thumb tier draws it for a fraction of
    # the full tier's cost, which is all the camera check needs.
    monkeypatch.setattr(build, "TIER_WIDTH", {"thumb": build.TIER_WIDTH["thumb"]})
    seen = []
    real = build.kit.Scene

    def spy(camera):
        seen.append(camera)
        return real(camera)

    build.kit.Scene = spy
    try:
        for unit in build.UNITS:
            build.bake_unit(unit, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    finally:
        build.kit.Scene = real
    # A rail's head-on drawing is the one other view, and the bake picks that camera too.
    assert seen and all(c is kit.ART_CAMERA or c is kit.FACE_CAMERA for c in seen)


def test_the_open_box_turtle_has_no_lid_and_the_enclosed_one_does():
    assert box_turtle.UNIT.tray.dome == []
    assert box_turtle.ENCLOSED.tray.dome


def test_a_lid_keeps_its_corners_at_the_trays_point_count():
    square = [(0.0, 0.0), (0.0, 10.0), (1.0, 10.0), (1.0, 0.0)]
    fitted = kit.fit_cap_points(square)
    assert len(fitted) == kit.CAP_POINTS
    assert all(corner in fitted for corner in square)


def test_a_long_lid_is_thinned_to_the_trays_point_count():
    long = [(i / 19, float(i)) for i in range(20)]
    fitted = kit.fit_cap_points(long)
    assert len(fitted) == kit.CAP_POINTS
    assert fitted[0] == long[0] and fitted[-1] == long[-1]


def test_the_generator_refuses_a_lid_or_cheek_the_tray_cannot_draw():
    with pytest.raises(ValueError):
        kit.fit_cap_points([(0.0, 0.0)])
    with pytest.raises(ValueError):
        kit.check_cheek([(0.0, 0.0), (0.5, 1.0), (0.5, 2.0)])


def test_the_ams_ht_lid_clears_its_spool():
    profile = ams_ht._lid_profile()
    for y, z in profile:
        dy = y - ams_ht.SPOOL_Y
        if abs(dy) < ams_ht.SPOOL_R and z > ams_ht.BODY_Z + 0.01:
            assert z >= ams_ht.SPOOL_Z + (ams_ht.SPOOL_R**2 - dy**2) ** 0.5 - 0.002


def test_units_differ_by_their_fronts():
    def colors(unit):
        return {part[5] for part in (unit.tray.front or kit.classic_front(unit.tray))}

    assert colors(ace_pro.UNIT) != colors(cfs.UNIT)
    assert 0xee6a1f in colors(ace_pro.UNIT)
    assert 0xee6a1f not in colors(cfs.UNIT)


def _saturation(fill):
    r, g, b = kit.rgb(fill)
    return max(r, g, b) - min(r, g, b)


@pytest.mark.parametrize("tier", ["full", "thumb"])
def test_only_the_bmcu_levers_carry_colour(tier):
    scene = kit.Scene(kit.ART_CAMERA)
    bmcu.UNIT.draw_art(scene, ["#ffffff"] * 4, tier)
    shell = [i for i in scene.items if i.lane is None and i.fill.startswith("#") and len(i.fill) == 7]
    levers = [i for i in shell if i.tag == "lever"]
    assert len({tuple(i.points[0]) for i in levers}) >= 4
    assert all(_saturation(i.fill) > 40 for i in levers)
    assert not [i.fill for i in shell if i.tag != "lever" and _saturation(i.fill) > 12]


def test_the_bmcu_tray_front_is_neutral_but_for_its_levers():
    tinted = {part[5] for part in bmcu.UNIT.tray.front if _saturation(kit.hexc(kit.rgb(f"{part[5]:06x}"))) > 12}
    assert tinted == {int(bmcu.LEVER[1:], 16)}


def test_the_night_owl_spools_rest_on_the_base_and_share_its_width():
    assert night_owl.UNIT.lanes == 2
    half = night_owl.SPOOL_R / 0.42 * 0.294 / 2 / night_owl.SCALE
    for xc in night_owl.CENTERS:
        assert 0 < xc - half and xc + half < night_owl.W
    touch = math.hypot(night_owl.SPOOL_Y - night_owl.ROLLER_Y, night_owl.SPOOL_Z - night_owl.ROLLER_Z)
    assert touch == pytest.approx(night_owl.LOCAL_R + night_owl.ROLLER_R)


def test_the_ams_lite_hangs_two_spools_off_each_face_of_its_slab():
    seen = {}
    real = spool.draw_spool
    ams_lite.spool.draw_spool = lambda sc, center, radius, color, c, lane, **k: seen.setdefault(lane, center)
    try:
        ams_lite.UNIT.draw_art(kit.Scene(kit.ART_CAMERA), ["#ffffff"] * 4, "full")
    finally:
        ams_lite.spool.draw_spool = real
    width = ams_lite.SPOOL_R / 0.42 * 0.294
    for lanes, side in (((0, 1), -1), ((2, 3), 1)):
        for lane in lanes:
            assert side * seen[lane][0] - width / 2 > ams_lite.SLAB_T * ams_lite.SCALE
        assert {seen[lane][1] > 0 for lane in lanes} == {True, False}
    # Holders 1 and 4 share the high back end, 2 and 3 the low front one.
    assert seen[0][1:] == seen[3][1:] and seen[1][1:] == seen[2][1:]
    assert seen[0][2] > seen[1][2]


@pytest.mark.parametrize("unit", [bmcu, night_owl, ams_lite], ids=["bmcu", "night_owl", "ams_lite"])
def test_a_scaled_unit_draws_the_one_spool_size(unit):
    assert unit.SPOOL_R == 0.25
    seen = []
    real = spool.draw_spool
    unit.spool.draw_spool = lambda sc, center, radius, *a, **k: seen.append(radius)
    try:
        unit.UNIT.draw_art(kit.Scene(kit.ART_CAMERA), ["#ffffff"] * unit.UNIT.lanes, "full")
    finally:
        unit.spool.draw_spool = real
    assert seen == [0.25] * unit.UNIT.lanes


def test_a_scaled_scene_scales_lengths_and_strokes():
    scene = kit.Scene(kit.ART_CAMERA)
    kit.ScaledScene(scene, 0.5).line([(1.0, 0.0, 0.0), (2.0, 0.0, 0.0)], "#000000", 0.02)
    direct = kit.Scene(kit.ART_CAMERA)
    direct.line([(0.5, 0.0, 0.0), (1.0, 0.0, 0.0)], "#000000", 0.01)
    assert scene.items[0].points == direct.items[0].points
    assert scene.items[0].stroke_width == direct.items[0].stroke_width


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


@pytest.mark.parametrize("unit", [u for u in SPOOL_UNITS if u not in TALL_UNITS], ids=lambda u: u.id)
def test_every_spool_draws_at_one_size_and_the_unit_fits_its_frame(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
    assert scene.spool_radius is not None
    vx, vy, vw, vh = scene._viewbox()
    assert vw / scene.spool_radius == pytest.approx(kit.ART_FRAME[0] / kit.ART_SPOOL_R)
    assert vh / scene.spool_radius == pytest.approx(kit.ART_FRAME[1] / kit.ART_SPOOL_R)
    xs = [p[0] for i in scene.items for p in i.points]
    ys = [p[1] for i in scene.items for p in i.points]
    assert vx <= min(xs) and max(xs) <= vx + vw
    assert vy <= min(ys) and max(ys) <= vy + vh


@pytest.mark.parametrize("lanes", emu.UNIT.lane_variants)
def test_a_variable_unit_draws_each_lane_count(lanes):
    scene = kit.Scene(kit.ART_CAMERA)
    emu.UNIT.draw_art(scene, ["#ffffff"] * lanes, "full")
    assert {i.lane for i in scene.items if i.lane is not None} == set(range(lanes))


@pytest.mark.parametrize("unit", [box_turtle.UNIT, box_turtle.ENCLOSED], ids=lambda u: u.id)
def test_a_box_turtle_is_drawn_with_two_to_eight_lanes(unit):
    assert unit.lane_variants == tuple(range(2, 9))
    c = spool.spool_constants(REPO)
    half = c["spool_width"] * (box_turtle.SPOOL_R / c["flange_radius"]) / 2
    for lanes in unit.lane_variants:
        scene = kit.Scene(kit.ART_CAMERA)
        unit.draw_art(scene, ["#ffffff"] * lanes, "full")
        assert {i.lane for i in scene.items if i.lane is not None} == set(range(lanes))
        centers = box_turtle.centers(lanes)
        assert centers[0] - half > 0 and centers[-1] + half < box_turtle.width(lanes)


def test_the_quattro_box_is_drawn_with_four_lanes_only():
    assert quattro_box.UNIT.lanes == 4
    assert quattro_box.UNIT.lane_variants == ()
    scene = kit.Scene(kit.ART_CAMERA)
    quattro_box.UNIT.draw_art(scene, ["#ffffff"] * 4, "full")
    assert {i.lane for i in scene.items if i.lane is not None} == set(range(4))


def test_quattro_spools_stay_inside_the_body():
    c = spool.spool_constants(REPO)
    half = c["spool_width"] * (quattro_box.SPOOL_R / c["flange_radius"]) / 2
    centers = quattro_box.centers()
    assert len(centers) == 4
    assert centers[0] - half > quattro_box.BEVEL
    assert centers[-1] + half < quattro_box.W - quattro_box.BEVEL
    assert quattro_box.SPOOL_Y + quattro_box.SPOOL_R < quattro_box.D
    assert quattro_box.SPOOL_Z + quattro_box.SPOOL_R < quattro_box.H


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


def test_the_shell_table_records_which_lane_counts_have_art():
    table = build.generate_shell_table([emu.UNIT, ace_pro.UNIT])

    def row(uid):
        return next(line for line in table.splitlines() if line.strip().startswith('{"%s"' % uid))

    assert ", 0x17e, " in row("emu")
    assert row("ace_pro").rstrip().endswith("0x0},")


def test_a_unit_wider_than_the_frame_widens_it_to_fit():
    scene = kit.Scene(kit.ART_CAMERA)
    emu.UNIT.draw_art(scene, ["#ffffff"] * 8, "full")
    vx, vy, vw, vh = scene._viewbox()
    assert vw / scene.spool_radius > kit.ART_FRAME[0] / kit.ART_SPOOL_R
    xs = [p[0] for i in scene.items for p in i.points]
    assert vx <= min(xs) and max(xs) <= vx + vw


@pytest.mark.parametrize("unit", TALL_UNITS, ids=lambda u: u.id)
def test_a_unit_taller_than_the_frame_grows_it_and_keeps_its_shape(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
    vx, vy, vw, vh = scene._viewbox()
    assert vh / scene.spool_radius > kit.ART_FRAME[1] / kit.ART_SPOOL_R
    assert vw / vh == pytest.approx(kit.ART_FRAME[0] / kit.ART_FRAME[1])
    ys = [p[1] for i in scene.items for p in i.points]
    assert vy <= min(ys) and max(ys) <= vy + vh


def test_each_yammu_drawing_is_its_own_drawers_slice_of_the_cabinet():
    def slice_of(unit):
        scene = kit.Scene(kit.ART_CAMERA)
        unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
        ys = [p[1] for i in scene.items if i.lane is not None for p in i.points]
        return sum(ys) / len(ys), any(i.tag == "grill" for i in scene.items)

    upper_lanes, upper_has_skirt = slice_of(yammu.UPPER)
    lower_lanes, lower_has_skirt = slice_of(yammu.LOWER)
    # Screen y grows downward: the upper drawer's lanes sit higher, and only the lower slice
    # stands on the skirt.
    assert upper_lanes < lower_lanes
    assert lower_has_skirt and not upper_has_skirt


def test_the_whole_yammu_cabinet_numbers_its_lanes_from_the_top_drawer_down():
    scene = kit.Scene(kit.ART_CAMERA)
    yammu.UNIT.draw_art(scene, ["#ffffff"] * 8, "full")

    def height(lanes):
        ys = [p[1] for i in scene.items if i.lane in lanes for p in i.points]
        return sum(ys) / len(ys)

    assert height(range(0, 4)) < height(range(4, 8))


FEEDERS = [bmcu.UNIT, mmx.UNIT, three_ms.UNIT, ad5x_ifs.UNIT, elegoo_canvas.UNIT]


@pytest.mark.parametrize("unit", FEEDERS, ids=lambda u: u.id)
def test_a_feeders_stub_look_frames_its_own_body_with_one_tube_per_lane(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.stub_art(scene, ["#ffffff"] * unit.lanes, "full")
    assert scene.spool_radius is None
    tubes = [i for i in scene.items if i.lane is not None]
    assert {i.lane for i in tubes} == set(range(unit.lanes))
    assert all(not i.closed for i in tubes)
    assert all(i.layer == "back" for i in tubes)


@pytest.mark.parametrize("unit", FEEDERS, ids=lambda u: u.id)
def test_a_feeders_spool_look_stands_in_the_shared_frame(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
    assert scene.spool_radius == 0.25
    assert any(i.layer == "front" for i in scene.items)


@pytest.mark.parametrize("unit", FEEDERS, ids=lambda u: u.id)
def test_a_feeder_shows_a_slim_strip_and_no_enclosure(unit):
    t = unit.tray
    assert t.dome == []
    assert t.front_wall_px <= 16
    assert not t.lid_spans_row


def test_a_feeder_bakes_both_looks(tmp_path):
    build.bake_unit(mmx.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    root = tmp_path / mmx.UNIT.id
    for sub in (root, root / "stubs"):
        assert json.loads((sub / "manifest.json").read_text())["lanes"] == mmx.UNIT.lanes
        assert (sub / "full_lane3.png").is_file()


def test_a_unit_without_a_stub_look_bakes_only_its_own_art(tmp_path):
    build.bake_unit(ace_pro.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    assert not (tmp_path / ace_pro.UNIT.id / "stubs").exists()


def test_the_shell_table_records_which_units_have_a_stub_look():
    table = build.generate_shell_table([mmx.UNIT, ace_pro.UNIT])

    def row(uid):
        return next(line for line in table.splitlines() if line.strip().startswith(chr(123) + chr(34) + uid))

    assert ", 2, true, 0x0" in row("mmx")
    assert row("ace_pro").rstrip().endswith("false, 0x0},")


@pytest.mark.parametrize("unit", FEEDERS, ids=lambda u: u.id)
def test_a_tube_ends_clear_of_the_inlet_it_leaves(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.stub_art(scene, ["#ffffff"] * unit.lanes, "full")
    for tube in (i for i in scene.items if i.lane == 0):
        assert math.dist(tube.points[0], tube.points[-1]) > 0.08


def test_the_htlf_body_continues_below_its_outlets():
    assert htlf.PANEL_TOP > 0
    assert htlf.PANEL_TOP < htlf.OUTLET_Z < htlf.LID_Z0
    assert htlf.PROFILE[0] == (0.0, 0.0)


def test_the_htlfs_belt_wheel_shows_above_a_right_wall_that_dips_over_it():
    top = htlf.DIAL_Z + htlf.DIAL_R * 1.1
    assert top <= htlf.H
    dip = [z for y, z in htlf.RIGHT_WALL_PROFILE if abs(y - htlf.DIAL_Y) < htlf.DIAL_R * 1.2 and z < htlf.H]
    assert dip and max(dip) < top


def test_the_htlfs_lamps_are_the_hexagon_logo_where_there_is_room_and_squares_where_not():
    def lamp_items(tier):
        scene = kit.Scene(kit.ART_CAMERA)
        htlf.UNIT.draw_art(scene, ["#ffffff"] * 4, tier)
        return [i for i in scene.items if i.fill == htlf.LAMP]

    assert all(i.closed for i in lamp_items("thumb")) and len(lamp_items("thumb")) == 4
    full = lamp_items("full")
    assert len([i for i in full if not i.closed]) == 4 * 3


@pytest.mark.parametrize("unit", FEEDERS + [htlf.UNIT, claymore.UNIT, rail.ERCF, rail.TRADRACK], ids=lambda u: u.id)
def test_a_unit_in_front_of_loose_spools_leaves_them_the_plain_tray(unit):
    table = build.generate_shell_table([unit, ace_pro.UNIT])
    shells = table.split("const UnitShell kShells[] = {")[1].split("};")[0]
    rows = {line.split(",")[0].strip(" {\""): line.rstrip() for line in shells.splitlines() if line.startswith("    {\"")}
    assert unit.tray.plain_tray and rows[unit.id].endswith("true},")
    assert not ace_pro.UNIT.tray.plain_tray and not rows["ace_pro"].endswith("true},")


def test_the_htlf_face_has_an_outlet_under_each_inlet_and_no_carriage(tmp_path):
    scene = build.face_scene(htlf.UNIT, 4)
    row = build.face_row(scene, 4)
    gates, aspect, gate0, step, inlet_y, out_x, out_y = (float(v.rstrip("f")) for v in row.strip("{}").split(", "))
    assert gates == 4 and step > 0
    assert out_x == gate0 and out_y > inlet_y
    assert not [i for i in scene.items if i.layer == "carriage"]
    build.bake_unit(htlf.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    face = tmp_path / htlf.UNIT.id / "face" / "4"
    assert (face / "body.png").is_file() and not (face / "carriage.png").exists()


@pytest.mark.parametrize("unit", [htlf.UNIT, claymore.UNIT], ids=lambda u: u.id)
def test_the_htlfs_stand_in_front_of_their_spools_so_they_draw_a_stub_per_lane_and_none(unit):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * unit.lanes, "full")
    assert scene.spool_radius is None
    assert {i.lane for i in scene.items if i.lane is not None} == set(range(unit.lanes))
    assert unit.stub_art is None


def test_the_claymores_lanes_sit_over_its_four_hex_lamps_and_the_shell_covers_their_stubs():
    # The lane pitch is the CAD's, wider across the middle; each stub starts behind the shell.
    assert len(claymore.CENTERS) == claymore.UNIT.lanes == 4
    pitches = [b - a for a, b in zip(claymore.CENTERS, claymore.CENTERS[1:])]
    assert pitches[1] > pitches[0] and pitches[1] > pitches[2]
    scene = kit.Scene(kit.ART_CAMERA)
    claymore.UNIT.draw_art(scene, ["#ffffff"] * 4, "full")
    layers = {i.layer for i in scene.items if i.lane is not None}
    assert "front" not in layers
    assert any(i.layer == "front" and i.lane is None for i in scene.items)


def test_the_canvas_shell_lets_its_dark_frame_show():
    scene = kit.Scene(kit.ART_CAMERA)
    elegoo_canvas.UNIT.stub_art(scene, ["#ffffff"] * 4, "full")
    panes = [i for i in scene.items if i.lane is None and i.closed and i.fill == elegoo_canvas.SMOKE]
    assert panes and all(i.opacity < 0.5 for i in panes)
    assert any(i.fill == elegoo_canvas.FRAME or i.fill.startswith("#0") or i.fill.startswith("#1") for i in scene.items)
RAILS = [rail.ERCF, rail.TRADRACK]


def _rail_scene(unit, gates, tier="full"):
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * gates, tier)
    return scene


@pytest.mark.parametrize("unit", RAILS, ids=lambda u: u.id)
@pytest.mark.parametrize("gates", (4, 6, 8, 9, 12))
def test_a_rail_draws_a_filament_stub_per_gate_and_no_spools(unit, gates):
    assert gates in unit.lane_variants
    scene = _rail_scene(unit, gates)
    assert {i.lane for i in scene.items if i.lane is not None} == set(range(gates))
    assert scene.spool_radius is None
    assert not [i for i in scene.items if i.lane is not None and i.layer != "back"]


@pytest.mark.parametrize("unit", RAILS, ids=lambda u: u.id)
def test_a_rail_runs_along_x_at_the_shared_camera(unit):
    assert unit.carriage_step(6) == (rail.PITCH, 0.0, 0.0)
    step_x, step_y = kit.carriage_step(_rail_scene(unit, 6), unit.carriage_step(6))
    yaw, pitch = math.radians(27), math.radians(20)
    assert step_x > 0
    assert step_y / step_x == pytest.approx(math.tan(yaw) * math.sin(pitch))


@pytest.mark.parametrize("unit", RAILS, ids=lambda u: u.id)
@pytest.mark.parametrize("gates", (4, 12))
def test_the_carriage_stays_in_the_frame_at_every_gate(unit, gates):
    scene = _rail_scene(unit, gates)
    carriage = [i for i in scene.items if i.layer == "carriage"]
    assert carriage and all(i.lane is None for i in carriage)
    vx, vy, vw, vh = scene._viewbox()
    step_x, step_y = kit.carriage_step(scene, unit.carriage_step(gates))
    for gate in (0, gates - 1):
        dx, dy = gate * step_x * vw, gate * step_y * vw
        for item in carriage:
            for x, y in item.points:
                assert vx <= x + dx <= vx + vw
                assert vy <= y + dy <= vy + vh


def test_the_carriage_bakes_to_its_own_layer_and_only_rails_have_one(tmp_path):
    build.bake_unit(rail.ERCF, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    build.bake_unit(ace_pro.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    manifest = json.loads((tmp_path / rail.ERCF.id / "6" / "manifest.json").read_text())
    for tier in ("full", "thumb"):
        assert (tmp_path / rail.ERCF.id / "6" / manifest["tiers"][tier]["carriage"]).is_file()
    ace = json.loads((tmp_path / ace_pro.UNIT.id / "manifest.json").read_text())
    assert "carriage" not in ace["tiers"]["full"]


def test_the_shell_table_records_the_carriage_track_per_gate_count():
    table = build.generate_shell_table([rail.ERCF])
    scene = _rail_scene(rail.ERCF, 9)
    step_x, step_y = kit.carriage_step(scene, rail.ERCF.carriage_step(9))
    _, _, vw, vh = scene._viewbox()
    assert f"{{9, {step_x:.5f}f, {step_y:.5f}f, {vw / vh:.5f}f}}" in table
    assert "k_ercf_rail_carriage, 5," in table


def test_units_without_a_carriage_keep_their_table_row_shape():
    table = build.generate_shell_table([ace_pro.UNIT])
    assert "carriage" not in table


@pytest.mark.parametrize("unit", RAILS, ids=lambda u: u.id)
def test_a_rails_face_art_puts_every_gate_in_line_and_the_coupler_inside(unit):
    assert unit.tray.combiner == "internal"
    for gates in unit.lane_variants:
        scene = build.face_scene(unit, gates)
        row = build.face_row(scene, gates)
        _, aspect, gate0, step, inlet_y, out_x, out_y = (float(v.rstrip("f")) for v in row.strip("{}").split(", "))
        projected = [scene.camera.project(p) for p in scene.anchors.inlets]
        assert len(projected) == gates
        # One step per gate, at one height: the runtime places every inlet from gate 0's.
        assert all(abs((b[0] - a[0]) - (projected[1][0] - projected[0][0])) < 1e-9 for a, b in zip(projected, projected[1:]))
        assert all(abs(p[1] - projected[0][1]) < 1e-9 for p in projected)
        assert 0 < gate0 < gate0 + (gates - 1) * step < 1 and 0 < inlet_y < 1
        assert 0 < out_x < 1 and inlet_y < out_y < 1 and aspect > 1
    table = build.generate_shell_table([unit])
    assert f"constexpr RailFaceArt k_{unit.id}_face[] = {{{{4, " in table
    assert f"k_{unit.id}_face, {len(unit.lane_variants)}," in table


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


def test_the_shell_table_carries_each_arts_lane_geometry():
    table = _all_units_table()
    assert "constexpr ArtLaneGeom k_box_turtle_4_lanes[]" in table
    assert '{"box_turtle", 4, ' in table
    # A rail draws no spools and records none.
    assert "k_ercf_rail_6_lanes" not in table


@pytest.mark.parametrize("unit", [u for u in SPOOL_UNITS if u.id in ("ace_pro", "box_turtle", "ams_2_pro", "qidi_box", "cfs")], ids=lambda u: u.id)
def test_the_bake_records_the_units_bottom_edge(unit):
    scene = _art_scene(unit)
    geometry = build.art_lane_geometry(scene, unit.lanes)
    x0, y0, x1, y1 = build.art_bottom_edge(scene, geometry)
    vx, vy, vw, vh = scene._viewbox()
    drawn = build.art_drawn_box(scene)
    assert x0 < x1
    # Nothing of the body hangs below the edge across its span; only a foot or post may.
    for item in scene.items:
        xs = [(px - vx) / vw for px, _ in item.points]
        if item.blur or not xs or max(xs) - min(xs) < build.FOOT_WIDTH_SHARE * (drawn[2] - drawn[0]):
            continue
        for px, py in item.points:
            sx, sy = (px - vx) / vw, (py - vy) / vw
            if x0 <= sx <= x1:
                assert sy <= y0 + (y1 - y0) * (sx - x0) / (x1 - x0) + 1e-6
    # It is the unit's front bottom edge: it runs along the row, as world x projects.
    cam = kit.ART_CAMERA
    ax, ay = cam.project((0, 0, 0))
    bx, by = cam.project((1, 0, 0))
    assert math.atan2(y1 - y0, x1 - x0) == pytest.approx(math.atan2(by - ay, bx - ax), abs=math.radians(5))
    # And it spans every lane's column.
    for g in build.art_lane_geometry(scene, unit.lanes):
        assert x0 <= g.outlet[0] <= x1


@pytest.mark.parametrize("unit_id, raised", [("box_turtle", True), ("ace_pro", False), ("cfs", False)])
def test_a_units_feet_do_not_pull_its_bottom_edge_below_the_body(unit_id, raised):
    # The Box Turtle stands on corner posts below its rail; the lanes leave the rail. A box with
    # no feet keeps the lower hull's edge.
    unit = next(u for u in SPOOL_UNITS if u.id == unit_id)
    scene = _art_scene(unit)
    edge = build.art_bottom_edge(scene, build.art_lane_geometry(scene, unit.lanes))
    hull = build._hull_bottom_edge(scene)

    def y_at(e, x):
        return e[1] + (e[3] - e[1]) * (x - e[0]) / (e[2] - e[0])

    mid = (edge[0] + edge[2]) / 2
    if raised:
        assert y_at(edge, mid) < y_at(hull, mid) - 0.005
    else:
        assert y_at(edge, mid) == pytest.approx(y_at(hull, mid), abs=1e-6)


def test_the_shell_table_carries_each_arts_bottom_edge():
    table = _all_units_table()
    row = next(line for line in table.splitlines() if line.startswith('    {"box_turtle", 4, '))
    assert row.count("{") == 3  # the row, its drawn box and its bottom edge


def test_every_item_of_a_spool_belongs_to_its_lane():
    scene = _art_scene(box_turtle.UNIT)
    spool_items = [i for i in scene.items if i.spool is not None]
    # Flanges, core, filament and vents: far more than the lane's tintable filament alone.
    for lane in range(4):
        mine = [i for i in spool_items if i.spool == lane]
        tinted = [i for i in scene.items if i.lane == lane]
        assert len(mine) > len(tinted) > 0
        assert all(i.spool == lane for i in tinted)
    # Nothing outside draw_spool claims a spool.
    assert all(i.spool is None for i in scene.items if i.layer == "front")


@pytest.mark.parametrize("unit", SPOOL_UNITS, ids=lambda u: u.id)
def test_the_back_layer_and_each_lanes_stack_split_the_drawing_in_painter_order(unit):
    scene = _art_scene(unit)
    if not scene.spools:
        pytest.skip("draws no spools")
    back = scene.back_items()
    order = scene.lane_order()
    # Every lane is painted once, in the recorded order the runtime composes.
    assert sorted(order) == list(range(unit.lanes))
    stacks = [scene.lane_items(lane) for lane in order]
    # Every back-layer item lands in exactly one place, in its drawing order.
    painted = back + [i for stack in stacks for i in stack]
    assert painted == [i for i in scene.items if i.layer == "back"]
    # The back holds no part of any spool; a lane's stack holds its whole spool.
    assert all(i.spool is None for i in back)
    for lane, stack in zip(order, stacks):
        assert stack and stack[0].spool == lane
        assert all(i.spool in (None, lane) for i in stack)


def test_a_unit_painted_out_of_lane_order_records_its_order(tmp_path):
    def fake_render(svg_text, width, png_path):
        png_path.write_bytes(b"png")

    ams_lite = next(u for u in build.UNITS if u.id == "ams_lite")
    build.bake_unit(ams_lite, tmp_path, render=fake_render)
    manifest = json.loads(next(tmp_path.rglob("manifest.json")).read_text())
    assert manifest["lane_order"] == _art_scene(ams_lite).lane_order() != sorted(manifest["lane_order"])
    # The generated table carries it; a unit painted in lane order leaves it out.
    table = _all_units_table()
    row = next(line for line in table.splitlines() if line.startswith('    {"ams_lite", 4, '))
    assert row.rstrip("},").endswith("{" + ", ".join(str(lane) for lane in manifest["lane_order"]))
    bt = next(line for line in table.splitlines() if line.startswith('    {"box_turtle", 4, '))
    assert bt.endswith("_lanes, true},")  # its spools turn; nothing after that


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


def test_only_a_drawing_with_more_than_spools_in_its_stacks_bakes_silhouettes(tmp_path):
    def fake_render(svg_text, width, png_path):
        png_path.write_bytes(b"png")

    emu = next(u for u in build.UNITS if u.id == "emu")
    build.bake_unit(emu, tmp_path, render=fake_render)
    manifest = json.loads((tmp_path / "emu" / "2" / "manifest.json").read_text())
    for lane, names in enumerate(manifest["tiers"]["full"]["lanes"]):
        assert names["silhouette"] == f"full_lane{lane}_silhouette.png"
    table = _all_units_table()
    rows = [line for line in table.splitlines() if line.startswith("    {\"") and "_lanes" in line]
    # Each row's spools turn, then its silhouettes flag.
    assert any(r.startswith('    {"emu", 2, ') and r.endswith("_lanes, true, true},") for r in rows)
    assert any(r.startswith('    {"box_turtle", 4, ') and r.endswith("_lanes, true},") for r in rows)


def test_a_baked_png_is_recompressed_losslessly(tmp_path):
    from PIL import Image

    scene = _art_scene(box_turtle.UNIT)
    png = tmp_path / "back.png"
    subprocess.run(["rsvg-convert", "-w", "300", "-o", str(png), "/dev/stdin"], input=scene.layer_svg("back", 300).encode(), check=True)
    plain = png.read_bytes()
    before = Image.open(png)
    before.load()
    build.optimize_png(png)
    after = Image.open(png)
    after.load()
    assert len(png.read_bytes()) < len(plain)
    assert (after.mode, after.size) == (before.mode, before.size)
    assert after.tobytes() == before.tobytes()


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


def test_the_vents_are_baked_whole_and_centered_on_the_near_flange():
    scene = _ace_scene()
    w, h = scene.vents_size(0, 320)
    assert w % 2 == 0 and h % 2 == 0
    svg = scene.vents_svg(0, 320, lit=False)
    vx, vy, vw, vh = (float(v) for v in svg.split('viewBox="')[1].split('"')[0].split())
    cx, cy = scene.camera.project(scene.spools[0]["near"])
    assert vx + vw / 2 == pytest.approx(cx) and vy + vh / 2 == pytest.approx(cy)
    hollow, lit = scene.vents_svg(0, 320, lit=False), scene.vents_svg(0, 320, lit=True)
    assert hollow.count("<polygon") > 0 and lit.count("<polygon") > 0
    # Nothing but the vents: the flange they turn on stays in the face layer.
    vents = scene._vent_items(0)
    assert hollow.count("<polygon") + lit.count("<polygon") == len(vents)


def test_a_near_flange_is_cut_by_every_lane_in_front_of_it_and_none_behind_nor_the_front():
    scene = _ace_scene()
    order = scene.lane_order()
    first, last = order[0], order[-1]
    over_first = {id(i) for i in scene._over_face(first)}
    over_last = {id(i) for i in scene._over_face(last)}
    assert all(id(i) in over_first for i in scene.lane_items(order[1]))
    assert not any(id(i) in over_last for m in order[:-1] for i in scene.lane_items(m))
    # The front layer, glass included, goes over the turning vents at runtime, not into the cut.
    assert not any(id(i) in over_first for i in scene.items if i.layer == "front")


def test_only_spools_of_one_size_with_vents_turn():
    assert _ace_scene().spools_turn()
    thumb = kit.Scene(kit.ART_CAMERA)
    ace_pro.UNIT.draw_art(thumb, ["#ffffff"] * 4, "thumb")
    assert not thumb.spools_turn()  # a thumbnail has no vents
    assert not kit.Scene(kit.ART_CAMERA).spools_turn()


def test_the_far_flange_bakes_its_own_face_and_vents(tmp_path):
    def fake_render(svg_text, width, png_path):
        png_path.write_bytes(b"png")

    build.bake_unit(ace_pro.UNIT, tmp_path, render=fake_render)
    full = json.loads((tmp_path / ace_pro.UNIT.id / "manifest.json").read_text())["tiers"]["full"]
    assert all(lane["far_face"] == f"full_lane{i}_far_face.png" for i, lane in enumerate(full["lanes"]))
    assert full["far_vents"] == "full_far_vents.png"
    scene = _ace_scene()
    far = scene._vent_items(0, far=True)
    assert far and all(i.lane is None for i in far)  # dark hollows only, never tinted


def test_a_far_flange_is_cut_by_its_own_core_and_near_flange_but_not_its_filament():
    scene = _ace_scene()
    over = {id(i) for i in scene._over_face(0, far=True)}
    own = [i for i in scene.items if i.spool == 0]
    near = [i for i in own if i.tag == "face"]
    filament = [i for i in own if i.lane == 0]
    assert near and all(id(i) in over for i in near)
    assert filament and not any(id(i) in over for i in filament)
    assert not any(id(i) in over for i in scene._vent_items(0, far=True))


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


def test_the_shell_table_records_the_region_masks_a_drawing_bakes():
    table = build.generate_shell_table([box_turtle.UNIT, ace_pro.UNIT])

    def row(uid):
        return next(line for line in table.splitlines() if line.strip().startswith('{"%s"' % uid))

    bits = sum(kit.unit_color_mask_bit(*key.split("_")) for key in BOX_TURTLE_MASKS[box_turtle.UNIT.id])
    # The region bits, the drawing's own main, accent and panels colors, then the regions its
    # tray body (main) and corner blocks (panels) are printed in.
    scene = kit.Scene(kit.ART_CAMERA)
    box_turtle.UNIT.draw_art(scene, ["#ffffff"] * 4, "full")
    defaults = ", ".join(f"0x{c[1:]}" for c in scene.region_bases())
    assert row("box_turtle").rstrip().endswith(f"0x{bits:02x}, {{{defaults}}}, 0, 2}},")
    assert row("ace_pro").rstrip().endswith("0x0},")


def test_a_unit_drawn_only_in_its_own_colors_bakes_no_region_masks(tmp_path):
    build.bake_unit(ace_pro.UNIT, tmp_path, render=lambda svg, w, path: path.write_bytes(b"png"))
    manifest = json.loads((tmp_path / ace_pro.UNIT.id / "manifest.json").read_text())
    assert all("regions" not in t for t in manifest["tiers"].values())
    assert not list((tmp_path / ace_pro.UNIT.id).glob("*_main*"))


def _alpha_at(svg_text, tmp_path, points):
    from PIL import Image

    png = tmp_path / "mask.png"
    build.rsvg_render(svg_text, 100, png)
    with Image.open(png) as im:
        im = im.convert("RGBA")
        return [im.getpixel((round(x * im.width), round(y * im.height)))[3] for x, y in points]


def test_a_region_mask_is_cut_by_a_solid_part_in_front_but_not_by_glass(tmp_path):
    scene = kit.Scene(kit.FACE_CAMERA)
    scene.margin = 0.0
    scene.layer = "front"

    def square(x0, x1, fill, opacity=1.0):
        scene.poly([(x0, -0.01, 0.0), (x1, -0.01, 0.0), (x1, -0.01, 1.0), (x0, -0.01, 1.0)], fill, opacity)

    with scene.painted("panels"):
        square(0.0, 3.0, "#336699")
    square(1.0, 2.0, "#000000")
    square(2.0, 3.0, "#8d8579", opacity=0.2)
    bare, solid, glass = _alpha_at(scene.region_color_svg("front", "panels", 100), tmp_path, [(0.15, 0.5), (0.5, 0.5), (0.85, 0.5)])
    assert bare == 255 and glass == 255
    assert solid == 0


def test_a_region_shade_carries_each_parts_light_against_the_regions_color():
    assert kit.region_gray("#336699", "#336699") == "#ffffff"
    dark = kit.region_gray(kit.scale("#336699", 0.5), "#336699")
    assert 0x70 <= kit.rgb(dark)[0] <= 0x90
    assert kit.region_gray("#ffffff", "#336699") == "#ffffff"


def _tri(scene, fill):
    scene.poly([(0, 0, 0), (1, 0, 0), (1, 0, 1)], fill)


def test_a_color_region_is_one_printed_color_lit_at_its_brightest_part():
    scene = kit.Scene(kit.ART_CAMERA)
    with scene.painted("panels"):
        _tri(scene, "#1f5a3e")
        _tri(scene, kit.shift("#1f6a4a", 30))
        _tri(scene, "#0e2c1f")
    # Its color is its brightest part, so every other part is a shade of it.
    assert scene.region_base("panels") == kit.shift("#1f6a4a", 30)
    assert scene.region_base("accent") is None

    with scene.painted("panels"):
        _tri(scene, "#b7a06e")
    with pytest.raises(ValueError):
        scene.region_base("panels")


@pytest.mark.parametrize("unit", BOX_TURTLES, ids=lambda u: u.id)
def test_the_box_turtle_regions_follow_its_printed_colors(unit):
    """Gold frame (main), drive blocks and trim (accent), green corners, panels and trays."""
    scene = kit.Scene(kit.ART_CAMERA)
    unit.draw_art(scene, ["#ffffff"] * 4, "full")
    main, accent, panels = scene.region_bases()
    assert kit.same_hue(main, box_turtle.FRAME)
    assert kit.same_hue(accent, box_turtle.HUB)
    assert kit.same_hue(panels, box_turtle.PANEL) and not kit.same_hue(panels, box_turtle.FRAME)


def test_a_roller_with_printed_ends_paints_them_and_not_its_barrel():
    scene = kit.Scene(kit.ART_CAMERA)
    barrel, end = "#c02020", "#2050c0"
    kit.roller(scene, 0.0, 0.3, 0.2, 0.2, 0.1, barrel, end, end_face=kit.scale(end, 0.6), end_hub=end, solid=True, flange_region="main")
    painted = [i for i in scene.items if i.region == "main"]
    plain = [i for i in scene.items if i.region is None]
    assert painted and plain
    assert all(kit.same_hue(i.fill, end) for i in painted)
    assert all(kit.same_hue(i.fill, barrel) for i in plain)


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


def test_the_night_owl_and_quattro_box_regions_follow_their_printed_colors():
    owl = kit.Scene(kit.ART_CAMERA)
    night_owl.UNIT.draw_art(owl, ["#ffffff"] * 2, "full")
    main, accent, panels = owl.region_bases()
    # The navy base, the side plates, the inset panels.
    assert kit.same_hue(main, night_owl.FRAME) and kit.same_hue(panels, night_owl.PANEL)
    assert accent is not None
    box = kit.Scene(kit.ART_CAMERA)
    quattro_box.UNIT.draw_art(box, ["#ffffff"] * 4, "full")
    main, accent, panels = box.region_bases()
    # The shell and the purple parts; nothing printed as panels.
    assert kit.same_hue(main, quattro_box.BODY) and kit.same_hue(accent, quattro_box.ACCENT)
    assert panels is None


def test_a_tray_color_tagged_with_a_region_must_be_a_shade_of_the_arts():
    regions, bases = build.unit_color_regions(box_turtle.UNIT)
    parts = kit.classic_front(box_turtle.UNIT.tray)
    build.check_tray_regions(box_turtle.UNIT, parts, bases)
    assert [p[7] for p in parts] == ["panels", "main", "accent", None, "panels", "panels"]

    red = dataclasses.replace(box_turtle.UNIT, tray=dataclasses.replace(box_turtle.UNIT.tray, body=0xC02020))
    with pytest.raises(ValueError, match="not a shade"):
        build.check_tray_regions(red, parts, bases)
    with pytest.raises(ValueError, match="does not paint"):
        build.check_tray_regions(box_turtle.UNIT, parts, ("", "", ""))
    stray = dataclasses.replace(box_turtle.UNIT.tray, regions={"lid": "main"})
    with pytest.raises(ValueError, match="tags only"):
        kit.classic_front(stray)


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


def test_a_rounded_lid_rolls_its_ends_in_by_the_edge_radius():
    prof = kit.arch_profile(0.0, 0.4, 0.1, 0.3)
    rings = kit.lid_rings(prof, 0.0, 1.0, edge_r=0.05)
    xs = [x for x, _ in rings]
    assert xs[0] == 0.0 and xs[-1] == 1.0 and xs == sorted(xs)
    crown = lambda p: max(z for _, z in p)
    # The end caps sit a full radius below the crown; the middle keeps the full profile.
    assert crown(rings[0][1]) == pytest.approx(0.25)
    assert crown(rings[-1][1]) == pytest.approx(0.25)
    assert crown(rings[len(rings) // 2][1]) == pytest.approx(0.3)
    # The feet stay on the base all the way round.
    assert all(min(z for _, z in p) == pytest.approx(0.1) for _, p in rings)


def test_a_lid_without_an_edge_radius_is_a_straight_extrusion():
    prof = kit.arch_profile(0.0, 0.4, 0.1, 0.3)
    assert kit.lid_rings(prof, 0.2, 0.8) == [(0.2, prof), (0.8, prof)]
