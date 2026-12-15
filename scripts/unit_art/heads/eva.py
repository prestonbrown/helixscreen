# SPDX-License-Identifier: GPL-3.0-or-later
"""EVA 2.4 with its standard front shroud and a BMG extruder: a green octagonal shroud round a 4010 hotend fan with a
large hub, a diamond mark above the fan and a screw at each fan corner, green duct arms below, and the black BMG with its
idler lever and tension knob on top.

Every vertex is a pixel measured off the EVA 2.4.2 CAD render of the BMG build (docs/assets/ALL.png in EVA-3D/eva-main,
the top row's right-hand head, cropped at 1820,20). That render is a perspective view of a row of heads, so the
right-hand head shows its right side while its front faces stay square on: the fan bore measures 222 by 219 px. The
shroud and duct are mirror-symmetric, so each is read on its left half, which no side wall overlaps, and mirrored about
column 170. The BMG is not symmetric and is read as it stands. Depths come from the side walls the render shows: the
BMG's 68 px side against its 33.4 mm depth sets the ratio, 0.34, the shroud's 80 px side then reads as 235 px.
The printed parts take the owner's color as main.
"""
import math

from ..head import Drawing, HeadDef
from . import dragonburner as db

# 6 px to the millimetre (the 4010 fan's 37 mm bore is 222 px), on Dragon Burner's millimetre scale.
PX = 1.0 / (127.9 * 6.0)
CENTER, BASE_ROW = 170, 840  # the shroud's centre column, and the duct's underside


def _px(half, row):
    """A point given as its distance from the centre column and its row, in head units."""
    return (half * PX, (BASE_ROW - row) * PX)


def _col(col, row):
    """A point on the asymmetric BMG, given as its column and row."""
    return _px(col - CENTER, row)


def mirror_half(left):
    """A symmetric outline from its measured left half, listed top to bottom as (half, row)."""
    right = [_px(h, r) for h, r in left]
    return [(-x, z) for x, z in right] + [(x, z) for x, z in reversed(right) if x != 0]


# Shroud front, left half, top to bottom: the top edge's corner, the chamfer down to the side, the side's top and foot,
# and the bottom chamfer to the bottom edge.
SHROUD = [(60, 424), (104, 505), (118, 530), (118, 720), (75, 748)]
# Duct arms, left half, from the top centre round the outside to the underside.
DUCT = [(0, 772), (90, 772), (109, 780), (121, 790), (125, 800), (123, 810), (110, 820), (88, 830), (63, 840)]
FAN_ROW, FAN_BORE, FAN_RIM, FAN_HUB = 617.5, 110, 116, 70
SCREW_HALF, SCREW_ROWS, SCREW_R = 98, (521.5, 709), 14
DIAMOND_ROW, DIAMOND_R, DIAMOND_LINE = 461, 28.5, 4.5
# The BMG's front, as it stands: the left side, the chamfered top left, the top and its small right chamfer.
BMG = [(45, 430), (45, 232), (117, 150), (152, 132), (265, 116), (287, 133), (287, 430)]
BMG_SCREWS = [(75, 240), (75, 415), (252, 392)]
BADGE = [(62, 300), (80, 272), (250, 270), (265, 285), (265, 340), (250, 355), (80, 357), (62, 330)]
LEVER = [(283, 330), (283, 80), (288, 40), (296, 20), (312, 20), (318, 35), (325, 75), (325, 330)]
KNOB_ROW, SHAFT_R, KNOB_R = 145, 15, 36
SHAFT_COLS, KNOB_COLS = (325, 377), (377, 402)
BLOCK_HALF, BLOCK_ROWS = 56.5, (752, 792)
COLLET_COL = 200

# Depths behind the shroud's front, in px.
SHROUD_DEPTH, BORE_DEPTH, DUCT_FRONT, DUCT_DEPTH = 235, 8, 5, 90
BMG_FRONT, BMG_DEPTH, LEVER_FRONT, LEVER_DEPTH = 10, 200, 6, 40
HOTEND_Y = 120

# Render colors read off the CAD view.
FACE, SIDE, DUCT_GREEN, RIM = "#479800", "#459200", "#51ac00", "#6ed512"
BORE, BLADE, HUB, MARK = "#101a02", "#2c2c2c", "#272727", "#0d1c00"
SCREW, SOCKET = "#0b0b0a", "#3a3a3a"
BMG_FACE, BMG_SIDE, BMG_BADGE, BONDTECH = "#2d2d2d", "#202020", "#262626", "#b8452a"
LEVER_FACE, LEVER_EDGE, SHAFT, KNOB = "#303030", "#7a7a7a", "#5a5a5a", "#252525"
BLOCK_GREY = "#8b8b8b"

TIP = (0.0, HOTEND_Y * PX, (BASE_ROW - 857) * PX)


def _y(px):
    return px * PX


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], 0.0, r_top=10 * PX, r_tip=3 * PX, z_tip=TIP[2])
    (x0, z0), (x1, z1) = _px(-BLOCK_HALF, BLOCK_ROWS[1]), _px(BLOCK_HALF, BLOCK_ROWS[0])
    d.solid([(x0, z0), (x1, z0), (x1, z1), (x0, z1)], _y(HOTEND_Y - 60), _y(HOTEND_Y + 60), BLOCK_GREY)


def _bmg(d):
    d.solid([_col(c, r) for c, r in BMG], _y(BMG_FRONT), _y(BMG_FRONT + BMG_DEPTH), BMG_SIDE, amb=0.8, dif=0.3, spec=0.05)
    d.scene.poly([(x, _y(BMG_FRONT) - 0.0005, z) for x, z in (_col(c, r) for c, r in BMG)], BMG_FACE)
    top = _col(COLLET_COL, 124)[1]
    d.collet(_col(COLLET_COL, 0)[0], _y(BMG_FRONT + BMG_DEPTH / 2), top)
    if d.detail:
        d.scene.poly([(x, _y(BMG_FRONT) - 0.001, z) for x, z in (_col(c, r) for c, r in BADGE)], BMG_BADGE)
        cx, cz = _col(85, 322)
        d.disc(cx, cz, 9 * PX, _y(BMG_FRONT) - 0.0015, BONDTECH, sides=16)
        d.disc(cx, cz, 5 * PX, _y(BMG_FRONT) - 0.002, BMG_BADGE, sides=12)
        for c, r in BMG_SCREWS:
            cx, cz = _col(c, r)
            d.disc(cx, cz, SCREW_R * PX, _y(BMG_FRONT) - 0.0015, SCREW, sides=16)
            d.disc(cx, cz, 6 * PX, _y(BMG_FRONT) - 0.002, SOCKET, sides=6)


def _lever(d):
    outline = [_col(c, r) for c, r in LEVER]
    d.solid(outline, _y(LEVER_FRONT), _y(LEVER_FRONT + LEVER_DEPTH), LEVER_FACE, amb=0.8, dif=0.3, spec=0.1)
    d.scene.poly([(x, _y(LEVER_FRONT) - 0.0005, z) for x, z in outline], LEVER_FACE)
    if d.detail:
        d.scene.line([(_col(303, 40)[0], _y(LEVER_FRONT) - 0.001, _col(303, 40)[1]),
                      (_col(303, 300)[0], _y(LEVER_FRONT) - 0.001, _col(303, 300)[1])], LEVER_EDGE, 6 * PX)
    cy, cz = _y(LEVER_FRONT + LEVER_DEPTH / 2), _col(0, KNOB_ROW)[1]
    db._cylinder_x(d, cy, cz, SHAFT_R * PX, _col(SHAFT_COLS[0], 0)[0], _col(SHAFT_COLS[1], 0)[0], SHAFT, SHAFT, n=12)
    db._cylinder_x(d, cy, cz, KNOB_R * PX, _col(KNOB_COLS[0], 0)[0], _col(KNOB_COLS[1], 0)[0], KNOB, "#2f2f2f", n=20)


def _shroud(d):
    outline = mirror_half(SHROUD)
    with d.scene.painted("main"):
        d.solid(outline, 0.0, _y(SHROUD_DEPTH), SIDE, amb=0.7, dif=0.5, spec=0.1)
        d.scene.poly([(x, -0.0005, z) for x, z in outline], FACE)
        d.disc(0.0, _px(0, FAN_ROW)[1], FAN_RIM * PX, -0.001, RIM, sides=40)
    fz = _px(0, FAN_ROW)[1]
    d.disc(0.0, fz, FAN_BORE * PX, -0.0015, BORE, sides=40, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for i in range(7):
            t = 2 * math.pi * i / 7
            pts = []
            for k, s in ((FAN_HUB / FAN_BORE, 0.0), (0.97, 0.3), (0.97, 0.55), (FAN_HUB / FAN_BORE, 0.42)):
                pts.append((FAN_BORE * PX * k * math.cos(t + s), _y(BORE_DEPTH) - 0.002, fz + FAN_BORE * PX * k * math.sin(t + s)))
            d.scene.poly([(x, -0.002, z) for x, _, z in pts], BLADE)
    d.disc(0.0, fz, FAN_HUB * PX, -0.0025, HUB, sides=32, amb=0.85, dif=0.3, spec=0.05)
    for row in SCREW_ROWS:
        for s in (-1, 1):
            x, z = s * SCREW_HALF * PX, _px(0, row)[1]
            d.disc(x, z, SCREW_R * PX, -0.002, SCREW, sides=16)
            if d.detail:
                d.disc(x, z, 6 * PX, -0.0025, SOCKET, sides=6)
    if d.detail:
        _, dz = _px(0, DIAMOND_ROW)
        r = DIAMOND_R * PX
        outer = [(0.0, dz + r), (r, dz), (0.0, dz - r), (-r, dz)]
        inner_r = r - DIAMOND_LINE * PX * math.sqrt(2)
        inner = [(0.0, dz + inner_r), (inner_r, dz), (0.0, dz - inner_r), (-inner_r, dz)]
        d.scene.poly([(x, -0.002, z) for x, z in outer], MARK)
        with d.scene.painted("main"):
            d.scene.poly([(x, -0.0025, z) for x, z in inner], FACE)


def _duct(d):
    outline = mirror_half(list(reversed(DUCT)))
    with d.scene.painted("main"):
        d.solid(outline, _y(DUCT_FRONT), _y(DUCT_FRONT + DUCT_DEPTH), DUCT_GREEN, bevel=_y(12), amb=0.55, dif=0.45, spec=0.1)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _hotend(d)
    _bmg(d)
    _lever(d)
    _shroud(d)
    _duct(d)


HEAD = HeadDef("eva", "EVA", draw_art, TIP, entry=(_col(COLLET_COL, 0)[0], _y(BMG_FRONT + BMG_DEPTH / 2), _col(0, 124)[1] + 0.035), size=1.29)
