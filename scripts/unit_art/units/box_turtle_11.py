# SPDX-License-Identifier: GPL-3.0-or-later
"""Armored Turtle Box Turtle 1.1: a black body with gold accents, a cube-lattice front, lit corner
posts and a light window per lane. Spools rest on top as on the 1.0."""
import math

from .. import kit, spool
from ..kit import TrayShellDef, UnitDef
from . import box_turtle as bt
from .box_turtle import D, LANE_COUNTS, POST, SPOOL_R, SPOOL_Y, TOP, TRAY_PX_PER_UNIT, centers, width

BODY = "#25262b"
RAIL_COLOR = "#303137"
GROOVE = "#0c0c0e"
GOLD = "#b8985a"
GOLD_DARK = "#8f7440"
LATTICE_SIDE = "#3c3d44"
DIFFUSER = "#f6ecd0"
WINDOW = "#eeeadc"
PLATE = "#121315"
BADGE = "#1b1c1f"
FACE_Z0, FACE_Z1 = 0.04, 0.18
BAND_Z0, BAND_Z1 = 0.058, 0.1415
PLATE_Z0, PLATE_Z1 = 0.1445, 0.1665
CELL = 0.0385
BAR = 0.8
POST_TOP = TOP + 0.075
CAP_Z = 0.045
CHAMFER = 0.014
FOOT = 0.05


def _cubes(sc, x0, x1, z0, z1, to_plane, color, skip=(), cell=CELL):
    """Cube-lattice clusters (a hexagon of three rhombi), pointy side up, filling the band; the
    clusters touching a rectangle of skip are left out."""
    dx, dz = math.sqrt(3) * cell, 1.5 * cell
    rows = int((z1 - z0 - 2 * cell) / dz) + 1
    z_first = z0 + (z1 - z0 - (2 * cell + (rows - 1) * dz)) / 2 + cell
    for row in range(rows):
        z = z_first + row * dz
        x = x0 + dx * (0.5 if row % 2 else 1.0)
        while x < x1 - dx / 2:
            v = [(x + cell * math.cos(math.pi / 6 + k * math.pi / 3), z + cell * math.sin(math.pi / 6 + k * math.pi / 3)) for k in range(6)]
            for a in (0, 2, 4):
                quad = [(x, z), v[a], v[(a + 1) % 6], v[(a + 2) % 6]]
                cx = sum(p[0] for p in quad) / 4
                cz = sum(p[1] for p in quad) / 4
                inset = [(cx + (p[0] - cx) * BAR, cz + (p[1] - cz) * BAR) for p in quad]
                xs, zs = [p[0] for p in inset], [p[1] for p in inset]
                if any(min(xs) < r[1] and max(xs) > r[0] and min(zs) < r[3] and max(zs) > r[2] for r in skip):
                    continue
                sc.poly([to_plane(p, q) for p, q in inset], color, tag="lattice")
            x += dx


def _octagon(x0, y0, x1, y1, ch):
    """A footprint with its corners cut, counterclockwise from the front right."""
    return [(x1 - ch, y0), (x1, y0 + ch), (x1, y1 - ch), (x1 - ch, y1), (x0 + ch, y1), (x0, y1 - ch), (x0, y0 + ch), (x0 + ch, y0)]


def _corner_cover(sc, cx, cy):
    """A tall corner cover: a chamfered shaft under a wider chamfered cap, on a gold foot."""
    with sc.painted("accent"):
        sc.prism(_octagon(cx + POST / 2 - FOOT / 2, cy + POST / 2 - FOOT / 2, cx + POST / 2 + FOOT / 2, cy + POST / 2 + FOOT / 2, 0.006), 0.0, 0.02, GOLD, amb=0.8, dif=0.5, spec=0.2)
    with sc.painted("panels"):
        sc.prism(_octagon(cx, cy, cx + POST, cy + POST, CHAMFER), 0.02, POST_TOP - CAP_Z, BODY, amb=0.78, dif=0.55, spec=0.25, power=14)
        e = 0.008
        sc.prism(_octagon(cx - e, cy - e, cx + POST + e, cy + POST + e, CHAMFER + e), POST_TOP - CAP_Z, POST_TOP, RAIL_COLOR, amb=0.8, dif=0.55, spec=0.3, power=14)
        sc.poly([(px, py, POST_TOP) for px, py in _octagon(cx - e, cy - e, cx + POST + e, cy + POST + e, CHAMFER + e)], kit.shift(RAIL_COLOR, 24))


def _strip(x0, x1, z0, z1, to_plane, end=0.012, cut=0.008):
    """A tall narrow light strip with angled ends, as (a, z) points mapped onto a plane."""
    pts = [(x0 + cut, z0), (x1 - cut, z0), (x1, z0 + end), (x1, z1 - end), (x1 - cut, z1), (x0 + cut, z1), (x0, z1 - end), (x0, z0 + end)]
    return [to_plane(a, b) for a, b in pts]


def draw_art(sc, colors, tier):
    detail = tier == "full"
    c = spool.spool_constants(bt._REPO)
    cam = sc.camera
    lanes = len(colors)
    w = width(lanes)
    foot = [(0, 0), (0, D), (w, D), (w, 0)][::-1]
    sc.poly([(0.0, 0.02, 0), (w + 0.03, 0.02, 0), (w + 0.03, D + 0.03, 0), (0, D + 0.03, 0)], "#000", 0.55, blur=True)
    # The trays under the spools are gold.
    with sc.painted("accent"):
        sc.poly([(0.02, 0.02, TOP), (w - 0.02, 0.02, TOP), (w - 0.02, D - 0.02, TOP), (0.02, D - 0.02, TOP)], GOLD_DARK)
    for cx in (0.0, w - POST):
        _corner_cover(sc, cx, D - POST)
    for lane, (xc, col) in enumerate(zip(centers(lanes), colors)):
        spool.draw_spool(sc, (xc, SPOOL_Y, TOP + 0.18), SPOOL_R, col, c, lane, detail=detail)
        kit.outlet(sc, lane, (xc, 0.035, TOP + 0.028))

    sc.layer = "front"
    with sc.painted("main"):
        sc.prism(foot, 0.018, TOP, BODY, amb=0.8, dif=0.5, spec=0.15, power=20)
    front = kit.shade(cam, BODY, (0, -1, 0), amb=0.8, dif=0.45, spec=0)
    side = kit.shade(cam, BODY, (1, 0, 0), amb=0.72, dif=0.42, spec=0)
    fx0, fx1 = POST, w - POST
    sc.poly(bt._front_rect(fx0, fx1, FACE_Z0, FACE_Z1, y=-0.0015), front)
    sc.poly(bt._side_rect(w + 0.0015, POST, D - POST, FACE_Z0, FACE_Z1), side)
    # Black extrusion rails along the face's bottom and top, each with a groove.
    front_rail = kit.shade(cam, RAIL_COLOR, (0, -1, 0), amb=0.85, dif=0.45, spec=0)
    side_rail = kit.shade(cam, RAIL_COLOR, (1, 0, 0), amb=0.8, dif=0.42, spec=0)
    with sc.painted("main"):
        for z0, z1 in ((FACE_Z0, BAND_Z0 - 0.003), (PLATE_Z1 + 0.0005, FACE_Z1)):
            sc.poly(bt._front_rect(fx0, fx1, z0, z1, y=-0.002), front_rail)
            sc.poly(bt._side_rect(w + 0.002, POST, D - POST, z0, z1), side_rail)
            zg = (z0 + z1) / 2
            sc.line([(fx0 + 0.004, -0.0025, zg), (fx1 - 0.004, -0.0025, zg)], GROOVE, 0.0045)
            sc.line([(w + 0.0025, POST + 0.004, zg), (w + 0.0025, D - POST - 0.004, zg)], GROOVE, 0.0045)
    # Two pairs of light windows, each in its own dark plate, either side of the long badge plate.
    mid = w / 2
    badge = 0.14 if lanes >= 4 else 0.0
    per_side = max(1, lanes // 2) if lanes >= 4 else lanes
    ww, gap = 0.07, 0.014
    plate_w = per_side * ww + (per_side - 1) * gap + 0.036
    plates = [(mid - plate_w / 2, mid + plate_w / 2)] if lanes < 4 else [(mid - badge - 0.025 - plate_w, mid - badge - 0.025), (mid + badge + 0.025, mid + badge + 0.025 + plate_w)]
    skip = [(a - 0.004, b + 0.004, PLATE_Z0 - 0.004, PLATE_Z1 + 0.01) for a, b in plates]
    if badge:
        skip.append((mid - badge - 0.004, mid + badge + 0.004, PLATE_Z0 - 0.004, PLATE_Z1 + 0.01))
    if detail:
        with sc.painted("accent"):
            _cubes(sc, fx0 + 0.008, fx1 - 0.008, BAND_Z0, BAND_Z1, lambda a, b: (a, -0.0025, b), GOLD, skip=skip)
        _cubes(sc, POST + 0.008, D - POST - 0.008, BAND_Z0, BAND_Z1, lambda a, b: (w + 0.0025, a, b), LATTICE_SIDE)
    else:
        with sc.painted("accent"):
            sc.poly(bt._front_rect(fx0 + 0.008, fx1 - 0.008, BAND_Z0, PLATE_Z0 - 0.006, y=-0.002), kit.scale(GOLD, 0.8))
    for x0, x1 in plates:
        sc.poly(bt._front_rect(x0, x1, PLATE_Z0, PLATE_Z1, y=-0.003), PLATE)
        left = (x0 + x1) / 2 - (per_side * ww + (per_side - 1) * gap) / 2
        for k in range(per_side):
            xa = left + k * (ww + gap)
            sc.poly(bt._front_rect(xa, xa + ww, PLATE_Z0 + 0.005, PLATE_Z1 - 0.005, y=-0.0035), WINDOW)
    if badge:
        sc.poly(bt._front_rect(mid - badge, mid + badge, PLATE_Z0, PLATE_Z1, y=-0.003), BADGE)
    for cx in (0.0, w - POST):
        _corner_cover(sc, cx, 0.0)
        xs = cx + POST / 2
        sc.poly(_strip(xs - 0.013, xs + 0.013, 0.05, POST_TOP - CAP_Z - 0.012, lambda a, b: (a, -0.0015, b)), DIFFUSER)
    sc.poly(_strip(POST / 2 - 0.013, POST / 2 + 0.013, 0.05, POST_TOP - CAP_Z - 0.012, lambda a, b: (w + 0.0015, a, b)), kit.shift(DIFFUSER, -30))
    for lane, xc in enumerate(centers(lanes)):
        roller = [(xc - 0.09, 0.05), (xc - 0.09, 0.1), (xc + 0.09, 0.1), (xc + 0.09, 0.05)][::-1]
        with sc.painted("accent"):
            sc.prism(roller, TOP, TOP + 0.03, GOLD, amb=0.85, dif=0.5, spec=0.3, power=14)
            hub = [(xc - 0.035, 0.035), (xc - 0.035, 0.115), (xc + 0.035, 0.115), (xc + 0.035, 0.035)]
            sc.prism(hub[::-1], TOP, TOP + 0.055, GOLD, amb=0.75, dif=0.5, spec=0.1)
            kit.sensor_region(sc, lane, "prep", [(a, b, z) for a, b in hub for z in (TOP, TOP + 0.055)])
            sc.poly([(a, b, TOP + 0.055) for a, b in hub], kit.shift(GOLD, 25))
        if detail:
            sc.line([(xc, 0.075, TOP + 0.055), (xc, 0.075, TOP + 0.17)], bt.STALK, 0.008)
            sc.line([(xc, 0.075, TOP + 0.165), (xc, 0.075, TOP + 0.19)], GOLD, 0.013)


def _shell():
    return TrayShellDef(
        cheek=[(0.0, 0.0), (1.0, 0.0)],
        dome=[],
        back_extra_px=0.0,
        front_wall_px=TOP * TRAY_PX_PER_UNIT,
        rail_px=8.0,
        cap_clearance_px=9.0,
        lid_spans_row=False,
        has_latch=False,
        body=int(BODY[1:], 16),
        panel=int(BODY[1:], 16),
        rail=int(GOLD[1:], 16),
        accent=int(GOLD[1:], 16),
        corner=int(BODY[1:], 16),
        regions={"body": "main", "rail": "accent", "accent": "accent", "panel": "panels", "corner": "panels"},
        combiner="internal",
    )


UNIT = UnitDef("box_turtle_11", 4, draw_art, _shell(), lane_variants=LANE_COUNTS)
