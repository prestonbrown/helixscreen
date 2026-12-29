#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Bake every unit's layers into assets/images/units and draw a contact sheet."""
import base64
import dataclasses
import io
import json
import math
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

from unit_art import head as head_kit, kit, png  # noqa: E402
from unit_art.heads import default, a4t, anthead, bambu, creality_k1, creality_k2, dragonburner, medusahc, artillery_m1, qidi, sovol_sv08, sovol_zero, anycubic_kobra_s1, eva, qidi_x3, creality_cr10, eva3, ratrig_vcore4, prusa_mk4, elegoo_neptune4, sovol_sv06, sovol_sv07, sovol_m1d, elegoo_centauri, ender3, flashforge_ad5, flashforge_creator5, snapmaker_u1, xol, jabberwocky, mini_stealthburner, stealthburner  # noqa: E402
from unit_art.units import (  # noqa: E402
    ace_pro,
    ad5x_ifs,
    ams,
    ams_2_pro,
    ams_lite,
    ams_ht,
    bmcu,
    box_turtle,
    box_turtle_11,
    btt_vivid,
    cfs,
    claymore,
    elegoo_canvas,
    emu,
    ff_vds,
    htlf,
    kms,
    mmx,
    night_owl,
    qidi_box,
    quattro_box,
    rail,
    three_ms,
    yammu,
)

UNITS = [
    ace_pro.UNIT,
    box_turtle.UNIT,
    box_turtle.ENCLOSED,
    box_turtle_11.UNIT,
    ams_2_pro.UNIT,
    ams.UNIT,
    ams_lite.UNIT,
    cfs.UNIT,
    qidi_box.UNIT,
    btt_vivid.UNIT,
    kms.UNIT,
    ams_ht.UNIT,
    bmcu.UNIT,
    night_owl.UNIT,
    quattro_box.UNIT,
    mmx.UNIT,
    htlf.UNIT,
    claymore.UNIT,
    three_ms.UNIT,
    ad5x_ifs.UNIT,
    elegoo_canvas.UNIT,
    emu.UNIT,
    ff_vds.UNIT,
    yammu.UNIT,
    yammu.UPPER,
    yammu.LOWER,
    rail.ERCF,
    rail.TRADRACK,
]
HEADS = [
    stealthburner.HEAD,
    mini_stealthburner.HEAD,
    dragonburner.HEAD,
    a4t.HEAD,
    anthead.HEAD,
    jabberwocky.HEAD,
    bambu.HEAD,
    creality_k1.HEAD,
    creality_k2.HEAD,
    ender3.HEAD,
    xol.HEAD,
    snapmaker_u1.HEAD,
    flashforge_ad5.HEAD,
    flashforge_creator5.HEAD,
    elegoo_centauri.HEAD,
    artillery_m1.HEAD,
    qidi.HEAD,
    sovol_sv08.HEAD,
    medusahc.HEAD,
    sovol_zero.HEAD,
    anycubic_kobra_s1.HEAD,
    eva.HEAD,
    qidi_x3.HEAD,
    creality_cr10.HEAD,
    eva3.HEAD,
    ratrig_vcore4.HEAD,
    prusa_mk4.HEAD,
    elegoo_neptune4.HEAD,
    sovol_sv06.HEAD,
    sovol_sv07.HEAD,
    sovol_m1d.HEAD,
    default.HEAD,
]
HEAD_TIER_HEIGHT = {"full": 160, "path": 72}
# A rail's head-on art, baked once at the tallest the path screen draws it.
FACE_HEIGHT = 240
FACE_MARGIN = 0.01
TIER_WIDTH = {"full": 320, "thumb": 40}
SAMPLE = ["#e2452f", "#ef7a2b", "#2e7fd0", "#d8dadd", "#63a83c", "#6a5597", "#3f9fb5", "#c9b458"]


def optimize_png(png_path):
    """Rewrite png_path as the smallest PNG of its picture in at most 256 colors."""
    from PIL import Image  # the bake's one dependency beyond rsvg-convert

    with Image.open(png_path) as original:
        size, rgba = original.size, original.convert("RGBA").tobytes()
    rgba = png.limit_colors(*size, rgba)
    packed = png.encode(*size, rgba)
    with Image.open(io.BytesIO(packed)) as decoded:
        if (decoded.size, decoded.convert("RGBA").tobytes()) != (size, rgba):
            raise RuntimeError(f"{png_path}: recompression changed the pixels")
    if len(packed) < png_path.stat().st_size:
        png_path.write_bytes(packed)


def store_layers(root):
    """Pack every layer under root, once a drawing is whole: the masks are worked out from its
    full-color layers."""
    for png_path in sorted(Path(root).rglob("*.png")):
        if png_path.read_bytes().startswith(b"\x89PNG\r\n"):
            optimize_png(png_path)


def own_region_pixels(base_path, regions):
    """Turn a layer's region masks into shares of what the layer draws, each pixel given to one region.

    The runtime recolors a region inside the drawing: it mixes the baked color toward the user's by the mask and
    keeps the drawing's own alpha (baked_art_fill_regions), so a mask says how much of what the layer draws at a
    pixel is the region. rsvg renders coverage instead, clipped to the layer's antialiased outline, which leaves
    every edge pixel of a part partly covered. A pixel where the regions make up at least half of what the layer
    draws goes whole to the region with the most of it; any other pixel keeps its region's coverage over the
    layer's. Shades are taken over in the same proportion. The other regions give a pixel up, so two fills never
    stack, and a pixel the layer leaves empty takes none. base_path is the layer's own PNG, regions a list of
    (mask path, shade path); only real renders are rewritten."""
    from PIL import Image  # the bake's one dependency beyond rsvg-convert

    paths = [base_path] + [p for pair in regions for p in pair]
    if not regions or not all(Path(p).read_bytes().startswith(b"\x89PNG") for p in paths):
        return
    with Image.open(base_path) as base:
        drawn = list(base.convert("RGBA").getchannel("A").tobytes())
    masks, shades = [], []
    for mask_path, shade_path in regions:
        with Image.open(mask_path) as m, Image.open(shade_path) as sh:
            masks.append(m.convert("RGBA"))
            shades.append(sh.convert("RGBA"))
    size = masks[0].size
    alpha = [list(m.getchannel("A").tobytes()) for m in masks]
    shade = [list(sh.getchannel("A").tobytes()) for sh in shades]
    for i, a in enumerate(drawn):
        values = [m[i] for m in alpha]
        total = sum(values)
        if total == 0:
            continue
        if a == 0:
            # Past the layer's outline a fill would paint where nothing is drawn.
            for k in range(len(regions)):
                alpha[k][i] = 0
                shade[k][i] = 0
            continue
        owner = values.index(max(values))
        for k in range(len(regions)):
            if k != owner:
                alpha[k][i] = 0
                shade[k][i] = 0
        share = values[owner]
        whole = share if 2 * min(total, a) >= a else a
        shade[owner][i] = min(255, round(shade[owner][i] * 255 / whole))
        alpha[owner][i] = min(255, round(share * 255 / whole))
    for (mask_path, shade_path), m, sh, a_mask, a_shade in zip(regions, masks, shades, alpha, shade):
        for img, channel, path in ((m, a_mask, mask_path), (sh, a_shade, shade_path)):
            out = Image.new("L", size)
            out.putdata(channel)
            img.putalpha(out)
            img.save(path)


def rsvg_render(svg_text, width, png_path):
    svg_path = png_path.with_suffix(".svg")
    svg_path.write_text(svg_text)
    try:
        subprocess.run(["rsvg-convert", "-w", str(width), "-o", str(png_path), str(svg_path)], check=True)
    finally:
        svg_path.unlink()


def art_dirs(unit, out_dir):
    """Each set of baked layers a unit has, with its lane count."""
    root = Path(out_dir) / unit.id
    if unit.lane_variants:
        return [(root / str(lanes), lanes) for lanes in unit.lane_variants]
    return [(root, unit.lanes)]


def stub_dirs(unit, out_dir):
    """Each set of baked layers of a unit's stub look; empty when it has none."""
    if unit.stub_art is None:
        return []
    root = Path(out_dir) / unit.id / "stubs"
    if unit.lane_variants:
        return [(root / str(lanes), lanes) for lanes in unit.lane_variants]
    return [(root, unit.lanes)]


def bake_unit(unit, out_dir, render=rsvg_render):
    for target, lanes in art_dirs(unit, out_dir):
        _bake_layers(unit.id, unit.draw_art, target, lanes, render, unit.carriage_step is not None)
    for target, lanes in stub_dirs(unit, out_dir):
        _bake_layers(unit.id, unit.stub_art, target, lanes, render, False)
    if unit.face_art is not None:
        for gates in face_gate_counts(unit):
            scene = face_scene(unit, gates)
            target = Path(out_dir) / unit.id / "face" / str(gates)
            target.mkdir(parents=True, exist_ok=True)
            _, _, vw, vh = scene._viewbox()
            width = round(FACE_HEIGHT * vw / vh)
            render(scene.layers_svg(("back", "front"), width), width, target / "body.png")
            if unit.carriage_step is not None:
                render(scene.layer_svg("carriage", width), width, target / "carriage.png")
    store_layers(Path(out_dir) / unit.id)


def face_gate_counts(unit):
    """The gate counts a unit's head-on art is baked for: each lane variant, or its one count."""
    return unit.lane_variants or (unit.lanes,)


def face_scene(unit, gates):
    """A rail's head-on drawing at one gate count, with the anchors it returned."""
    scene = kit.Scene(kit.FACE_CAMERA)
    scene.margin = FACE_MARGIN
    scene.anchors = unit.face_art(scene, gates, "full")
    return scene


def face_row(scene, gates):
    """The RailFaceArt row: the art's aspect, then its inlets and outlet as shares of its size."""
    vx, vy, vw, vh = scene._viewbox()

    def share(p):
        u, w = scene.camera.project(p)
        return (u - vx) / vw, (w - vy) / vh

    inlets = [share(p) for p in scene.anchors.inlets]
    step = inlets[1][0] - inlets[0][0] if len(inlets) > 1 else 0.0
    out_x, out_y = share(scene.anchors.outlet)
    return f"{{{gates}, {vw / vh:.5f}f, {inlets[0][0]:.5f}f, {step:.5f}f, {inlets[0][1]:.5f}f, {out_x:.5f}f, {out_y:.5f}f}}"


@dataclasses.dataclass
class LaneGeometry:
    """One lane of a baked drawing, in shares of its width from its top-left corner.

    far and near are the flange centers; ey and ez carry the flange's radius along world y and
    z, so the spool is every disc of radius 1 in that basis between them. wound and core are the
    full filament's and the core's radii in flange radii; box bounds the flange's cylinder.
    """

    far: tuple
    near: tuple
    ey: tuple
    ez: tuple
    wound: float
    core: float
    box: tuple
    outlet: tuple
    prep: tuple = ()  # the prep sensor's region as drawn: its outline's corners, x, y in turn
    mark: tuple = ()  # the part at the outlet its number badge stands clear of: x0, y0, x1, y1


def art_drawn_box(scene):
    """What the drawing covers, in shares of its width from its top-left corner."""
    vx, vy, vw, _ = scene._viewbox()
    pts = [p for i in scene.items if not i.blur for p in i.points]
    xs, ys = [p[0] for p in pts], [p[1] for p in pts]
    return ((min(xs) - vx) / vw, (min(ys) - vy) / vw, (max(xs) - vx) / vw, (max(ys) - vy) / vw)


def _hull_bottom_edge(scene, keep=lambda item: True):
    """The longest segment of the lower hull of the drawn items @p keep takes that runs along the
    row (within 5 degrees of world x as drawn), (x0, y0, x1, y1) in shares of the drawing's width;
    for a box in this camera, its front bottom edge, or a plinth's where it stands on one."""
    vx, vy, vw, _ = scene._viewbox()
    pts = sorted({((p[0] - vx) / vw, (p[1] - vy) / vw) for i in scene.items if not i.blur and keep(i)
                  for p in i.points})
    # Screen y grows downward, so the lower hull is the one bulging toward larger y.
    hull = []
    for p in pts:
        while len(hull) >= 2:
            (ax, ay), (bx, by) = hull[-2], hull[-1]
            if (bx - ax) * (p[1] - ay) - (by - ay) * (p[0] - ax) >= 0:
                hull.pop()
            else:
                break
        hull.append(p)
    ox, oy = scene.camera.project((0.0, 0.0, 0.0))
    rx, ry = scene.camera.project((1.0, 0.0, 0.0))
    along = math.atan2(ry - oy, rx - ox)

    def runs_along(seg):
        (ax, ay), (bx, by) = seg
        return abs(math.atan2(by - ay, bx - ax) - along) <= math.radians(5)

    segments = list(zip(hull, hull[1:]))
    a, b = max([s for s in segments if runs_along(s)] or segments, key=lambda s: math.dist(s[0], s[1]))
    return (a[0], a[1], b[0], b[1])


# A part this narrow, against the drawing's width, standing past every lane's outlet is a foot
# or a corner post: the unit stands on it, the lanes leave the body beside it.
FOOT_WIDTH_SHARE = 0.12


def art_bottom_edge(scene, geometry=()):
    """The unit's bottom edge the lanes leave from, (x0, y0, x1, y1) in shares of the drawing's
    width: the lower hull's edge along the row (_hull_bottom_edge()) of everything drawn but the
    feet and corner posts at its ends, which would pull it below the body the lanes leave."""
    vx, _, vw, _ = scene._viewbox()
    outlets = [g.outlet[0] for g in geometry]
    if not outlets:
        return _hull_bottom_edge(scene)
    drawn = art_drawn_box(scene)
    lo, hi = min(outlets), max(outlets)

    def body(item):
        xs = [(p[0] - vx) / vw for p in item.points]
        if not xs or max(xs) - min(xs) >= FOOT_WIDTH_SHARE * (drawn[2] - drawn[0]):
            return True
        return lo <= max(xs) and min(xs) <= hi

    return _hull_bottom_edge(scene, body)


def _hull(points):
    """The convex hull of points, at most MAX_REGION_POINTS corners, counter-clockwise."""
    pts = sorted(set(points))
    if len(pts) < 3:
        return pts

    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lower, upper = [], []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
            lower.pop()
        lower.append(p)
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
            upper.pop()
        upper.append(p)
    hull = lower[:-1] + upper[:-1]
    if len(hull) > MAX_REGION_POINTS:
        raise ValueError(f"a sensor region's outline has {len(hull)} corners, more than {MAX_REGION_POINTS}")
    return hull


# The most corners a baked sensor region keeps (ArtLaneGeom::prep).
MAX_REGION_POINTS = 8


def art_lane_geometry(scene, lane_count):
    """Each lane's spool and outlet in scene, or [] when the drawing has no spool per lane."""
    if any(lane not in scene.spools for lane in range(lane_count)):
        return []
    vx, vy, vw, _ = scene._viewbox()
    cam = scene.camera

    def share(p):
        u, w = cam.project(p)
        return ((u - vx) / vw, (w - vy) / vw)

    def along(p, d, r):
        a, b = cam.project(p), cam.project(tuple(c + r * k for c, k in zip(p, d)))
        return ((b[0] - a[0]) / vw, (b[1] - a[1]) / vw)

    out = []
    for lane in range(lane_count):
        sp = scene.spools[lane]
        r = sp["radius"]
        far, near = share(sp["far"]), share(sp["near"])
        ey, ez = along(sp["far"], (0, 1, 0), r), along(sp["far"], (0, 0, 1), r)
        hx, hy = math.hypot(ey[0], ez[0]), math.hypot(ey[1], ez[1])
        box = (min(far[0], near[0]) - hx, min(far[1], near[1]) - hy, max(far[0], near[0]) + hx, max(far[1], near[1]) + hy)
        xc = (sp["far"][0] + sp["near"][0]) / 2
        point = scene.outlets.get(lane, (xc, 0.0, 0.0))
        prep = _hull([share(p) for p in scene.sensors.get(lane, {}).get("prep", [])])
        marked = [share(p) for p in scene.marks.get(lane, [])]
        mark = (min(p[0] for p in marked), min(p[1] for p in marked), max(p[0] for p in marked),
                max(p[1] for p in marked)) if marked else ()
        out.append(LaneGeometry(far, near, ey, ez, sp["wound"] / r, sp["core"] / r, box, share(point),
                                tuple(v for p in prep for v in p), mark))
    return out


def _bake_layers(unit_id, draw, target, lane_count, render, has_carriage):
    target.mkdir(parents=True, exist_ok=True)
    manifest = {"id": unit_id, "lanes": lane_count, "tiers": {}}
    for tier, width in TIER_WIDTH.items():
        scene = kit.Scene(kit.ART_CAMERA)
        # White filament: its shading alone reaches the shade masks.
        draw(scene, ["#ffffff"] * lane_count, tier)
        back, front = f"{tier}_back.png", f"{tier}_front.png"
        render(scene.layer_svg("back", width), width, target / back)
        render(scene.layer_svg("front", width), width, target / front)
        lanes = []
        # A stack of nothing but its spool dims by recoloring itself; one with more needs the
        # spool's own outline to dim only the spool.
        silhouettes = scene.stacks_hold_more_than_spools()
        for lane in range(lane_count):
            names = {"color": f"{tier}_lane{lane}.png", "shade": f"{tier}_lane{lane}_shade.png"}
            render(scene.lane_color_svg(lane, width), width, target / names["color"])
            render(scene.lane_shade_svg(lane, width), width, target / names["shade"])
            if lane in scene.spools:
                names["body"] = f"{tier}_lane{lane}_body.png"
                render(scene.lane_body_svg(lane, width), width, target / names["body"])
                # Only the unit view marks lanes, and it draws the full tier.
                if tier == "full":
                    names["glow"] = f"{tier}_lane{lane}_glow.png"
                    render(scene.lane_glow_svg(lane, width), width, target / names["glow"])
                    if silhouettes:
                        names["silhouette"] = f"{tier}_lane{lane}_silhouette.png"
                        render(scene.lane_silhouette_svg(lane, width), width, target / names["silhouette"])
                    # A feeding spool turns its vents over its near flange (Scene.lane_face_svg).
                    if scene.spools_turn():
                        for key, far in (("face", False), ("far_face", True)):
                            names[key] = f"{tier}_lane{lane}_{key}.png"
                            render(scene.lane_face_svg(lane, width, far), width, target / names[key])
            lanes.append(names)
        manifest["tiers"][tier] = {"width": width, "back": back, "front": front, "lanes": lanes}
        # A printed unit's color regions: <tier>_<depth>_<region>.png and its _shade.png. Masks a
        # drawing no longer bakes go, so none is left behind for a region it dropped.
        for depth in kit.UNIT_COLOR_DEPTHS:
            for region in kit.UNIT_COLOR_REGIONS:
                for stale in target.glob(f"{tier}_{depth}_{region}*.png"):
                    stale.unlink()
        regions = {}
        for depth in kit.UNIT_COLOR_DEPTHS:
            owned = []
            for region in scene.regions(depth):
                stem = f"{tier}_{depth}_{region}"
                render(scene.region_color_svg(depth, region, width), width, target / f"{stem}.png")
                render(scene.region_shade_svg(depth, region, width), width, target / f"{stem}_shade.png")
                regions[f"{depth}_{region}"] = {"color": f"{stem}.png", "shade": f"{stem}_shade.png"}
                owned.append((target / f"{stem}.png", target / f"{stem}_shade.png"))
            own_region_pixels(target / f"{tier}_{depth}.png", owned)
        if regions:
            manifest["tiers"][tier]["regions"] = regions
        if tier == "full" and scene.spools_turn():
            # One set of vents for every lane, centered on lane 0's near flange.
            for key, lit, far in (("vents", False, False), ("vents_lit", True, False), ("far_vents", False, True)):
                name = f"{tier}_{key}.png"
                vents_w, _ = scene.vents_size(0, width, far)
                render(scene.vents_svg(0, width, lit, far), vents_w, target / name)
                manifest["tiers"][tier][key] = name
        if tier == "full":
            geometry = art_lane_geometry(scene, lane_count)
            if geometry:
                manifest["drawn"] = _rounded(art_drawn_box(scene))
                manifest["bottom_edge"] = _rounded(art_bottom_edge(scene, geometry))
                manifest["geometry"] = [_rounded(dataclasses.asdict(g)) for g in geometry]
                manifest["lane_order"] = scene.lane_order()
        if has_carriage:
            carriage = f"{tier}_carriage.png"
            render(scene.layer_svg("carriage", width), width, target / carriage)
            manifest["tiers"][tier]["carriage"] = carriage
    (target / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


def _rounded(value):
    if isinstance(value, float):
        return round(value, 5)
    if isinstance(value, (list, tuple)):
        return [_rounded(v) for v in value]
    if isinstance(value, dict):
        return {k: _rounded(v) for k, v in value.items()}
    return value


def _geometry_rows(unit):
    """(lanes, aspect, drawn box, bottom edge, ArtLaneGeom initialisers, silhouettes, lane order,
    whether every spool turns) per baked lane count."""
    rows = []
    for _, lanes in art_dirs(unit, "."):
        scene = kit.Scene(kit.ART_CAMERA)
        unit.draw_art(scene, ["#ffffff"] * lanes, "full")
        geometry = art_lane_geometry(scene, lanes)
        if not geometry:
            continue
        _, _, vw, vh = scene._viewbox()

        def f(v):
            return f"{v:.5f}f"

        def lane_row(g):
            fields = [f(v) for v in (*g.far, *g.near, *g.ey, *g.ez, g.wound, g.core, *g.box, *g.outlet)]
            if g.prep or g.mark:
                fields += ["{" + ", ".join(f(v) for v in g.prep) + "}", str(len(g.prep) // 2)]
            if g.mark:
                fields += ["{" + ", ".join(f(v) for v in g.mark) + "}"]
            return "{" + ", ".join(fields) + "}"

        lane_rows = [lane_row(g) for g in geometry]
        rows.append((lanes, vw / vh, art_drawn_box(scene), art_bottom_edge(scene, geometry), lane_rows,
                     scene.stacks_hold_more_than_spools(), scene.lane_order(),
                     scene.spools_turn()))
    return rows


def _trailing_fields(fields):
    """Optional trailing initialisers: every field up to the last that differs from its default."""
    last = max((i for i, (value, default) in enumerate(fields) if value != default), default=-1)
    return "".join(f", {value}" for value, _ in fields[: last + 1])


def generate_shell_table(units):
    """The C++ table of every unit's tray shape."""

    def fronts(parts):
        return ", ".join(
            f"{{FrontAnchor::{a}, {x0:.2f}f, {x1:.2f}f, {y0:.2f}f, {y1:.2f}f, 0x{c:06x}, {r}"
            f"{_trailing_fields([(str(region_index(region)), '-1')])}}}"
            for a, x0, x1, y0, y1, c, r, region in parts
        )

    def points(pts):
        return ", ".join(f"{{{d:.4f}f, {h:.2f}f}}" for d, h in pts)

    def carriage_rows(unit):
        rows = []
        for gates in unit.lane_variants:
            scene = kit.Scene(kit.ART_CAMERA)
            unit.draw_art(scene, ["#ffffff"] * gates, "full")
            step_x, step_y = kit.carriage_step(scene, unit.carriage_step(gates))
            _, _, vw, vh = scene._viewbox()
            rows.append(f"{{{gates}, {step_x:.5f}f, {step_y:.5f}f, {vw / vh:.5f}f}}")
        return rows

    out = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "// GENERATED by scripts/unit_art/build.py (make unit-art). Do not edit.",
        "// clang-format off",
        "",
        '#include "ams_unit_shell.h"',
        "",
        "#include <cstring>",
        "",
        "namespace helix::ui::tray {",
        "",
        "namespace {",
    ]
    rows = []
    for unit in units:
        t = unit.tray
        if t is None:
            continue
        kit.check_cheek(t.cheek)
        dome_points = kit.fit_cap_points(t.dome)
        parts = t.front if t.front is not None else kit.classic_front(t)
        out.append(f"constexpr FrontPart k_{unit.id}_front[] = {{{fronts(parts)}}};")
        out.append(f"constexpr ProfilePoint k_{unit.id}_cheek[] = {{{points(t.cheek)}}};")
        if dome_points:
            out.append(f"constexpr ProfilePoint k_{unit.id}_dome[] = {{{points(dome_points)}}};")
        dome = f"k_{unit.id}_dome" if dome_points else "nullptr"
        lid = "true" if t.lid_spans_row else "false"
        variants = sum(1 << lanes for lanes in unit.lane_variants)
        regions, bases = unit_color_regions(unit)
        check_tray_regions(unit, parts, bases)
        tagged = kit.tray_region(t)
        # The row's optional tail, in UnitShell's field order, each with its default.
        tail = [("nullptr, 0", "nullptr, 0"), ("nullptr, 0", "nullptr, 0"), (f"0x{t.lid_color:06x}", "0x000000"), (f"{t.spool_lift_px:.1f}f", "0.0f"), ("true" if t.plain_tray else "false", "false"), (f"0x{regions:02x}", "0x00"), (region_defaults(bases), "{}"), (str(region_index(tagged("body"))), "-1"), (str(region_index(tagged("corner"))), "-1")]
        if unit.carriage_step is not None:
            carriage = carriage_rows(unit)
            out.append(f"constexpr CarriageTrack k_{unit.id}_carriage[] = {{{', '.join(carriage)}}};")
            tail[0] = (f"k_{unit.id}_carriage, {len(carriage)}", "nullptr, 0")
        if unit.face_art is not None:
            faces = [face_row(face_scene(unit, gates), gates) for gates in face_gate_counts(unit)]
            out.append(f"constexpr RailFaceArt k_{unit.id}_face[] = {{{', '.join(faces)}}};")
            tail[1] = (f"k_{unit.id}_face, {len(faces)}", "nullptr, 0")
        track = _trailing_fields(tail)
        rows.append(
            f'    {{"{unit.id}", k_{unit.id}_cheek, {len(t.cheek)}, {dome}, {len(dome_points)}, {unit.lanes}, '
            f"{t.back_extra_px:.2f}f, {t.front_wall_px:.1f}f, {t.cap_clearance_px:.1f}f, "
            f"{lid}, Combiner::{combiner_name(unit)}, {'true' if t.port_block else 'false'}, 0x{t.body:06x}, 0x{t.corner:06x}, k_{unit.id}_front, {len(parts)}, {'true' if unit.stub_art else 'false'}, 0x{variants:x}{track}}},"
        )
    geoms = []
    for unit in units:
        if unit.tray is None:
            continue
        for lanes, aspect, drawn, edge, lane_rows, silhouettes, order, spins in _geometry_rows(unit):
            name = f"k_{unit.id}_{lanes}_lanes"
            out.append(f"constexpr ArtLaneGeom {name}[] = {{{', '.join(lane_rows)}}};")
            box = ", ".join(f"{v:.5f}f" for v in drawn)
            foot = ", ".join(f"{v:.5f}f" for v in edge)
            # The painter order only where it is not the lanes' own numbering.
            tail = _trailing_fields([
                ("true" if spins else "false", "false"),
                ("true" if silhouettes else "false", "false"),
                ("{" + ", ".join(str(lane) for lane in order) + "}", "{" + ", ".join(str(i) for i in range(lanes)) + "}"),
            ])
            geoms.append(f'    {{"{unit.id}", {lanes}, {aspect:.5f}f, {{{box}}}, {{{foot}}}, {name}{tail}}},')
    out += ["", "const UnitShell kShells[] = {"] + rows + ["};", "", "const UnitArtGeom kArtGeoms[] = {"] + geoms + ["};", "} // namespace", ""]
    out += [
        "const UnitShell* unit_shell_by_id(const char* id) {",
        "    for (const UnitShell& shell : kShells) {",
        "        if (std::strcmp(shell.id, id) == 0)",
        "            return &shell;",
        "    }",
        "    return nullptr;",
        "}",
        "",
        "const UnitArtGeom* unit_art_geometry(const char* id, int lanes) {",
        "    for (const UnitArtGeom& geom : kArtGeoms) {",
        "        if (geom.lanes == lanes && std::strcmp(geom.id, id) == 0)",
        "            return &geom;",
        "    }",
        "    return nullptr;",
        "}",
        "",
        "} // namespace helix::ui::tray",
        "",
    ]
    return "\n".join(out)


# World height, at size 1, of a head drawn at the app's nominal height.
COMBINERS = {"internal": "Internal", "external": "External", "none": "Absent"}


def unit_color_regions(unit):
    """UnitShell::color_regions and color_defaults: the region masks every baked lane count and
    tier of the unit carries, and the color each region is drawn from, in UNIT_COLOR_REGIONS
    order. A drawing whose regions differ between lane counts or tiers is refused, since the
    runtime loads a mask by the bit alone."""
    found = set()
    for _, lanes in art_dirs(unit, "."):
        for tier in TIER_WIDTH:
            scene = kit.Scene(kit.ART_CAMERA)
            unit.draw_art(scene, ["#ffffff"] * lanes, tier)
            bases = scene.region_bases()
            found.add((scene.color_regions(), bases if scene.color_regions() else ()))
    if len(found) != 1:
        raise ValueError(f"{unit.id}: its color regions differ between lane counts or tiers: {sorted(found)}")
    return found.pop()


def region_index(region):
    """A tray color's generated region: its UnitColorRegion value, -1 for none."""
    return -1 if region is None else kit.UNIT_COLOR_REGIONS.index(region)


def check_tray_regions(unit, parts, bases):
    """Refuse tray colors tagged with a region the art does not paint, or in another hue than
    the art's color for that region: the runtime shades each from the art's region color."""
    t = unit.tray
    tagged = kit.tray_region(t)
    colors = [(field, getattr(t, field), tagged(field)) for field in ("body", "corner")]
    colors += [(f"front part {i}", part[5], part[7]) for i, part in enumerate(parts)]
    for what, color, region in colors:
        if region is None:
            continue
        if region not in kit.UNIT_COLOR_REGIONS:
            raise ValueError(f"{unit.id}: tray {what} names region {region!r}; regions are {kit.UNIT_COLOR_REGIONS}")
        base = bases[kit.UNIT_COLOR_REGIONS.index(region)] if bases else None
        if not base:
            raise ValueError(f"{unit.id}: tray {what} is tagged {region!r}, which its art does not paint")
        if not kit.same_hue(f"#{color:06x}", base):
            raise ValueError(f"{unit.id}: tray {what} #{color:06x} is not a shade of its {region!r} color {base}")


def region_defaults(bases):
    """The generated color_defaults: each region's own color, 0 for a region not drawn."""
    if not bases:
        return "{}"
    return "{" + ", ".join(f"0x{int(b[1:], 16) if b else 0:06x}" for b in bases) + "}"


def combiner_name(unit):
    """The generated Combiner value: every unit names where its lanes merge."""
    if unit.tray.combiner not in COMBINERS:
        raise ValueError(
            f"{unit.id}: tray.combiner is {unit.tray.combiner!r}; take it from the table in "
            'docs/devel/UNIT_ART.md § "Combiner", and ask Preston for a unit not in it'
        )
    return COMBINERS[unit.tray.combiner]
HEAD_REFERENCE_HEIGHT = 1.18


def _head_frame(head):
    scene = kit.Scene(kit.ART_CAMERA)
    head.draw_art(scene, "full")
    return head_kit.head_frame(scene, head.tip, head.entry)


# The dark theme's panel behind a toolhead. A head passes when most of its outline stands off it by MIN_CONTRAST;
# one that does not has its darks lifted a little (still black to the eye) and its outline held above RIM_FLOOR.
DARK_PANEL = (34, 34, 38)
MIN_CONTRAST = 1.25
MAX_FAINT_OUTLINE = 0.25
DARK_LIFT, DARK_KNEE, RIM_FLOOR = 16, 96, 58


def _luminance(rgb):
    def linear(v):
        v /= 255
        return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4

    return 0.2126 * linear(rgb[0]) + 0.7152 * linear(rgb[1]) + 0.0722 * linear(rgb[2])


def _rim(image):
    """The pixels of an RGBA image that draw something and touch what it leaves empty."""
    w, h = image.size
    alpha = image.getchannel("A").load()

    def empty(x, y):
        return not (0 <= x < w and 0 <= y < h) or alpha[x, y] < 128

    return [(x, y) for y in range(h) for x in range(w)
            if alpha[x, y] and any(empty(x + dx, y + dy) for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)))]


def faint_outline_share(image):
    """How much of the outline is closer to the dark panel than MIN_CONTRAST."""
    px = image.load()
    outline = [_luminance(px[x, y]) for x, y in _rim(image) if px[x, y][3] >= 128]
    panel = _luminance(DARK_PANEL)
    faint = sum((max(v, panel) + 0.05) / (min(v, panel) + 0.05) < MIN_CONTRAST for v in outline)
    return faint / len(outline) if outline else 0.0


def lift_darks(image):
    """The image with its darks raised, fading out at DARK_KNEE, and its rim held at RIM_FLOOR or lighter."""
    out = image.copy()
    px = out.load()
    for y in range(out.height):
        for x in range(out.width):
            r, g, b, a = px[x, y]
            top = max(r, g, b)
            if a and top < DARK_KNEE:
                add = round(DARK_LIFT * (1 - top / DARK_KNEE))
                px[x, y] = (r + add, g + add, b + add, a)
    for x, y in _rim(out):
        r, g, b, a = px[x, y]
        # Weighted by how bright each channel looks, so a navy edge is lifted as far as a black one.
        add = round(RIM_FLOOR - (0.2126 * r + 0.7152 * g + 0.0722 * b))
        if add > 0:
            px[x, y] = (min(255, r + add), min(255, g + add), min(255, b + add), a)
    return out


def lift_faint_head(target):
    """Lift both tiers' bodies of a head whose outline fades into the dark panel."""
    from PIL import Image  # the bake's one dependency beyond rsvg-convert

    bodies = [target / f"{tier}.png" for tier in HEAD_TIER_HEIGHT]
    if not all(p.read_bytes().startswith(b"\x89PNG") for p in bodies):
        return
    with Image.open(target / "path.png") as path_body:
        if faint_outline_share(path_body.convert("RGBA")) <= MAX_FAINT_OUTLINE:
            return
    for body in bodies:
        with Image.open(body) as original:
            lifted = lift_darks(original.convert("RGBA"))
        lifted.save(body)


def bake_head(head, out_dir, render=rsvg_render):
    """One head at each tier: its body, the nozzle's tint and shade masks, and a printed head's
    color region masks."""
    target = Path(out_dir) / head.id
    target.mkdir(parents=True, exist_ok=True)
    frame = _head_frame(head)
    manifest = {"id": head.id, "aspect": round(frame.aspect, 4), "tiers": {}}
    for tier, height in HEAD_TIER_HEIGHT.items():
        scene = kit.Scene(kit.ART_CAMERA)
        head.draw_art(scene, tier)
        width = round(height * manifest["aspect"])
        names = {"back": f"{tier}.png", "tint": f"{tier}_tint.png", "shade": f"{tier}_shade.png"}
        render(scene.layer_svg("back", width), width, target / names["back"])
        render(scene.lane_color_svg(0, width), width, target / names["tint"])
        render(scene.lane_shade_svg(0, width), width, target / names["shade"])
        manifest["tiers"][tier] = {"width": width, "height": height, **names}
        # A head is one layer, so its regions bake at the back depth, named as a unit's are:
        # <tier>_back_<region>.png and its _shade.png. Masks of a region it no longer paints go.
        for stale in target.glob(f"{tier}_back_*.png"):
            stale.unlink()
        regions = {}
        owned = []
        for region in scene.regions("back"):
            stem = f"{tier}_back_{region}"
            render(scene.region_color_svg("back", region, width), width, target / f"{stem}.png")
            render(scene.region_shade_svg("back", region, width), width, target / f"{stem}_shade.png")
            regions[f"back_{region}"] = {"color": f"{stem}.png", "shade": f"{stem}_shade.png"}
            owned.append((target / f"{stem}.png", target / f"{stem}_shade.png"))
        own_region_pixels(target / names["back"], owned)
        if regions:
            manifest["tiers"][tier]["regions"] = regions
    lift_faint_head(target)
    store_layers(target)
    (target / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


def head_color_regions(head):
    """ToolheadArt::color_regions and color_defaults: the region masks both tiers of the head
    bake and each region's color, in UNIT_COLOR_REGIONS order. Tiers that differ are refused."""
    found = set()
    for tier in HEAD_TIER_HEIGHT:
        scene = kit.Scene(kit.ART_CAMERA)
        head.draw_art(scene, tier)
        bits = scene.color_regions()
        found.add((bits, scene.region_bases() if bits else ()))
    if len(found) != 1:
        raise ValueError(f"{head.id}: its color regions differ between tiers: {sorted(found)}")
    return found.pop()


def generate_head_table(heads):
    """The C++ table of every baked head's frame."""
    out = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "// GENERATED by scripts/unit_art/build.py (make unit-art). Do not edit.",
        "// clang-format off",
        "",
        '#include "toolhead_art.h"',
        "",
        "namespace helix::ui {",
        "",
        "const ToolheadArt kToolheadArt[] = {",
    ]
    for head in heads:
        frame = _head_frame(head)
        height = frame.world_height * head.size / HEAD_REFERENCE_HEIGHT
        regions, bases = head_color_regions(head)
        # A stock head leaves its region fields at their defaults.
        colors = f", 0x{regions:02x}, {region_defaults(bases)}" if regions else ""
        out.append(
            f'    {{ToolheadStyle::{head.style}, "{head.id}", {frame.aspect:.4f}f, {frame.tip_x:.4f}f, {frame.tip_y:.4f}f, '
            f"{height:.4f}f, {frame.entry_x:.4f}f, {frame.entry_y:.4f}f{colors}}},"
        )
    out += ["};", f"const int kToolheadArtCount = {len(heads)};", "", "} // namespace helix::ui", ""]
    return "\n".join(out)


def _png_uri(path):
    return "data:image/png;base64," + base64.b64encode(path.read_bytes()).decode()


def contact_sheet(out_dir, sheet_path):
    """Every unit composed from its real layers, on dark and light cards."""
    # An SVG mask recolours each lane the way the runtime will.
    # A row clears the 320 px box a tall unit's art fills.
    cells, x_step, row_h, y = [], 360, 340, 0
    roots = [root for unit in UNITS for root, _ in art_dirs(unit, out_dir) + stub_dirs(unit, out_dir)]
    for bg in ("#1a1b1e", "#e8e8ea"):
        x = 0
        cells.append(f'<rect x="0" y="{y}" width="{x_step * max(1, len(roots))}" height="{row_h}" fill="{bg}"/>')
        for root in roots:
            m = json.loads((root / "manifest.json").read_text())
            for tier, ox in (("full", 10), ("thumb", 335 - 40)):
                t = m["tiers"][tier]
                w = t["width"]
                h = w
                cells.append(f'<image x="{x + ox}" y="{y + 10}" width="{w}" height="{h}" preserveAspectRatio="xMidYMin" href="{_png_uri(root / t["back"])}"/>')
                for lane, names in enumerate(t["lanes"]):
                    mask_id = f"m{bg[1:]}{m['id']}{m['lanes']}{tier}{lane}"
                    if "body" in names:
                        cells.append(f'<image x="{x + ox}" y="{y + 10}" width="{w}" height="{h}" preserveAspectRatio="xMidYMin" href="{_png_uri(root / names["body"])}"/>')
                    cells.append(
                        f'<mask id="{mask_id}"><image x="{x + ox}" y="{y + 10}" width="{w}" height="{h}" preserveAspectRatio="xMidYMin" href="{_png_uri(root / names["color"])}"/></mask>'
                        f'<rect x="{x + ox}" y="{y + 10}" width="{w}" height="{h}" fill="{SAMPLE[lane % len(SAMPLE)]}" mask="url(#{mask_id})"/>'
                        f'<image x="{x + ox}" y="{y + 10}" width="{w}" height="{h}" preserveAspectRatio="xMidYMin" href="{_png_uri(root / names["shade"])}"/>'
                    )
                cells.append(f'<image x="{x + ox}" y="{y + 10}" width="{w}" height="{h}" preserveAspectRatio="xMidYMin" href="{_png_uri(root / t["front"])}"/>')
                if "carriage" in t:
                    cells.append(f'<image x="{x + ox}" y="{y + 10}" width="{w}" height="{h}" preserveAspectRatio="xMidYMin" href="{_png_uri(root / t["carriage"])}"/>')
            x += x_step
        y += row_h
    svg = f'<svg xmlns="http://www.w3.org/2000/svg" width="{x_step * max(1, len(roots))}" height="{y}">{"".join(cells)}</svg>'
    sheet_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = sheet_path.with_suffix(".svg")
    tmp.write_text(svg)
    subprocess.run(["rsvg-convert", "-o", str(sheet_path), str(tmp)], check=True)


def main():
    out = REPO / "assets/images/units"
    for unit in UNITS:
        bake_unit(unit, out)
    (REPO / "src/generated/ams_unit_shells_gen.cpp").write_text(generate_shell_table(UNITS))
    heads_out = REPO / "assets/images/toolheads"
    for head in HEADS:
        bake_head(head, heads_out)
    (REPO / "src/rendering/toolhead_art_gen.cpp").write_text(generate_head_table(HEADS))
    contact_sheet(out, REPO / "build/unit-art/contact_sheet.png")


if __name__ == "__main__":
    main()
