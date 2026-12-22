# SPDX-License-Identifier: GPL-3.0-or-later
"""Armored Turtle Box Turtle 1.1: a black body with gold accents, a cube-lattice front, lit corner
posts and a light window per lane. Spools rest on top as on the 1.0."""
import math

from .. import kit, spool
from ..kit import TrayShellDef, UnitDef
from . import box_turtle as bt
from .box_turtle import D, LANE_COUNTS, POST, SPOOL_R, SPOOL_Y, TOP, TRAY_PX_PER_UNIT, centers, width

BODY = "#1a1b1e"
GOLD = "#b8985a"
GOLD_DARK = "#8f7440"
LATTICE_SIDE = "#2b2c30"
DIFFUSER = "#f3e8c8"
WINDOW = "#e8e4d8"
BADGE = "#25262a"
FACE_Z0, FACE_Z1 = 0.04, 0.18
LATTICE_Z0, LATTICE_Z1 = 0.047, 0.124
WINDOW_Z0, WINDOW_Z1 = 0.136, 0.158
CELL = 0.0155
POST_TOP = TOP + 0.03
FOOT = 0.022


def _cubes(sc, x0, x1, z0, z1, to_plane, color, cell=CELL):
    """Cube-lattice cells (a hexagon of three rhombi) over a plane, pointy side up."""
    dx, dz = math.sqrt(3) * cell, 1.5 * cell
    row, z = 0, z0 + cell
    while z < z1 - cell:
        x = x0 + dx * (0.5 if row % 2 else 1.0)
        while x < x1 - dx / 2:
            v = [(x + cell * math.cos(math.pi / 6 + k * math.pi / 3), z + cell * math.sin(math.pi / 6 + k * math.pi / 3)) for k in range(6)]
            for a in (0, 2, 4):
                quad = [(x, z), v[a], v[(a + 1) % 6], v[(a + 2) % 6]]
                cx = sum(p[0] for p in quad) / 4
                cz = sum(p[1] for p in quad) / 4
                inset = [(cx + (p[0] - cx) * 0.86, cz + (p[1] - cz) * 0.86) for p in quad]
                sc.poly([to_plane(p, q) for p, q in inset], color, tag="lattice")
            x += dx
        z += dz
        row += 1


def _corner_cover(sc, cx, cy):
    """A chunky corner cover."""
    post = [(cx, cy), (cx, cy + POST), (cx + POST, cy + POST), (cx + POST, cy)][::-1]
    with sc.painted("panels"):
        sc.prism(post, 0.0, POST_TOP, BODY, amb=0.8, dif=0.5, spec=0.25, power=14)
        sc.poly([(cx, cy, POST_TOP), (cx + POST, cy, POST_TOP), (cx + POST, cy + POST, POST_TOP), (cx, cy + POST, POST_TOP)], kit.shift(BODY, 22))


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
    with sc.painted("accent"):
        for fx in (0.04, w - 0.04 - FOOT):
            for fy in (0.04, D - 0.04 - FOOT):
                sq = [(fx, fy), (fx, fy + FOOT), (fx + FOOT, fy + FOOT), (fx + FOOT, fy)][::-1]
                sc.prism(sq, 0.0, 0.02, GOLD, amb=0.8, dif=0.5, spec=0.2)
    front = kit.shade(cam, BODY, (0, -1, 0), amb=0.72, dif=0.42, spec=0)
    side = kit.shade(cam, BODY, (1, 0, 0), amb=0.72, dif=0.42, spec=0)
    fx0, fx1 = POST, w - POST
    sc.poly(bt._front_rect(fx0, fx1, FACE_Z0, FACE_Z1, y=-0.0015), front)
    sc.poly(bt._side_rect(w + 0.0015, POST, D - POST, FACE_Z0, FACE_Z1), side)
    if detail:
        with sc.painted("accent"):
            _cubes(sc, fx0 + 0.012, fx1 - 0.012, LATTICE_Z0, LATTICE_Z1, lambda a, b: (a, -0.0025, b), GOLD)
        _cubes(sc, POST + 0.012, D - POST - 0.012, LATTICE_Z0, LATTICE_Z1, lambda a, b: (w + 0.0025, a, b), LATTICE_SIDE)
    else:
        with sc.painted("accent"):
            sc.poly(bt._front_rect(fx0 + 0.012, fx1 - 0.012, LATTICE_Z0, LATTICE_Z1, y=-0.002), kit.scale(GOLD, 0.85))
    # A light window per lane along the face's top edge, a badge plate where the unit splits in half.
    half = lanes // 2
    for lane, xc in enumerate(centers(lanes)):
        ww = min(0.13, bt.PITCH * 0.5)
        sc.poly(bt._front_rect(xc - ww / 2, xc + ww / 2, WINDOW_Z0, WINDOW_Z1, y=-0.003), WINDOW)
    if lanes % 2 == 0:
        mid = centers(lanes)[half - 1] / 2 + centers(lanes)[half] / 2
        sc.poly(bt._front_rect(mid - 0.07, mid + 0.07, WINDOW_Z0, WINDOW_Z1, y=-0.003), BADGE)
    # Front corner covers with their lit diffusers.
    for cx in (0.0, w - POST):
        _corner_cover(sc, cx, 0.0)
        sc.poly(bt._front_rect(cx + 0.012, cx + POST - 0.012, 0.03, POST_TOP - 0.02, y=-0.001), DIFFUSER)
    sc.poly(bt._side_rect(w + 0.001, 0.012, POST - 0.012, 0.03, POST_TOP - 0.02), kit.shift(DIFFUSER, -25))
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
