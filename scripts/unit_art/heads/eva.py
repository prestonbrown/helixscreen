# SPDX-License-Identifier: GPL-3.0-or-later
"""EVA 2.4 with its standard front shroud and a BMG extruder: a green octagonal shroud round a 4010 hotend fan with a
large hub, a diamond boss above the fan, a screw boss at each fan corner and slanted vents in its right side; two duct
wings either side of the heater block and nozzle below; and the black BMG with its chamfered corner, logo plate, idler
lever rising above it and tension knob to the right.

Every vertex is a pixel traced off the line edges of the EVA 2.4.2 CAD render of the BMG build (docs/assets/ALL.png in
EVA-3D/eva-main, the top row's right-hand head, cropped at 1820,20). The render is a perspective view of a row of heads:
the right-hand head's front faces stay square on (the fan bore is 222 by 219 px), and a point further back lands further
right, by 0.34 px per px of depth (the BMG's 68 px side against its 33.4 mm depth). So a front-facing part at depth y
traced at column c sits at c - 0.34 y; that one ratio places the heater block, the nozzle, the duct wings and the parts
behind the shroud. The shroud is mirror-symmetric, so its left half, which no side wall overlaps, is traced and mirrored
about column 170. The BMG and its lever are not symmetric and are traced as they stand. The printed parts take the
owner's color as main.
"""
import math

from ..head import Drawing, HeadDef, circle
from . import dragonburner as db

# 6 px to the millimetre (the 4010 fan's 37 mm bore is 222 px), on Dragon Burner's millimetre scale.
PX = 1.0 / (127.9 * 6.0)
CENTER, BASE_ROW = 170, 840  # the shroud's centre column, and the duct wings' underside
SHIFT = 0.34  # columns a point moves right per px of depth, in the render


def _px(half, row):
    """A point given as its distance from the centre column and its row, in head units."""
    return (half * PX, (BASE_ROW - row) * PX)


def _col(col, row, depth=0.0):
    """A point on an asymmetric part, given as its traced column and row and the depth of the face it lies on."""
    return _px(col - CENTER - SHIFT * depth, row)


def _y(px):
    return px * PX


def mirror_half(left):
    """A symmetric outline from its traced left half, listed top to bottom as (half, row)."""
    right = [_px(h, r) for h, r in left]
    return [(-x, z) for x, z in right] + [(x, z) for x, z in reversed(right) if x != 0]


def _front(d, pts, y, color, stroke=None):
    d.scene.poly([(x, y, z) for x, z in pts], color, stroke=stroke if d.detail else None, sw=2.5 * PX)


# Shroud front, left half, top to bottom: the top edge's corner, the chamfer to the side, the side, the bottom chamfer.
SHROUD = [(52, 420), (80, 452), (98, 470), (107, 490), (114, 510), (120, 530), (120, 720), (111, 730), (90, 740), (82, 745)]
# The funnel under the shroud down to the heater block, left half.
# Behind the front bezel the shroud is square-topped, and its lower back reaches further down than the bezel.
BODY_TOP, BODY_TOP_Y = [(85, 438), (105, 455), (120, 490), (120, 720)], (30, 235)
BODY_LOW, BODY_LOW_Y = [(120, 700), (120, 735), (108, 760), (89, 770), (60, 776)], (120, 235)
BEZEL_DEPTH = 40
FUNNEL = [(82, 745), (77, 750), (68, 760), (36, 773)]
FAN_ROW, FAN_RING, FAN_LIP, FAN_BORE, FAN_HUB, BLADES = 617.5, 118, 115, 110, 70, 7
SCREW_HALF, SCREW_ROWS, BOSS_R, SCREW_R = 98, (521.5, 709), 19, 11
DIAMOND_ROW, DIAMOND_R = 461, 30
# Slanted vents in the right side, each as (depth, row) at its two ends.
VENTS = [((132, 510), (94, 545)), ((79, 552), (59, 585)), ((50, 597), (29, 617))]
VENT_W = 16
# Round bosses on the left and right sides near the front, as (row, radius); they stand out to KNOB_OUT.
SIDE_KNOBS, KNOB_OUT, KNOB_Y = [(634, 19), (681, 16)], 137, 20

# The BMG's front, as it stands: the left side, the chamfered top left, the top and its small right chamfer.
BMG = [(95, 520), (85, 455), (64, 440), (45, 430), (45, 232), (118, 150), (160, 130), (265, 115), (287, 133), (287, 520)]
# Behind its front plate the BMG's top falls away: its right side's top edge runs from row 235 at BMG_PLATE back to
# row 300 at its back.
BMG_PLATE, BMG_SLOPE = 115, (235, 300)
CAP = (201, 124, 115, 19)  # column, foot row, top row, radius of the filament inlet on top
BMG_SCREWS = [(75, 236), (72, 406), (248, 390)]
BADGE = [(62, 300), (80, 272), (250, 270), (265, 285), (265, 340), (250, 355), (80, 357), (62, 330)]
LOGO = (85, 322)
# The idler lever, as it stands: its front face, and the lit bevel between front and side.
LEVER = [(283, 318), (283, 80), (288, 45), (296, 20), (300, 20), (305, 40), (309, 60), (309, 318), (296, 334)]
LEVER_BEVEL = [(304, 30), (309, 30), (309, 300), (304, 300)]
KNOB_ROW, KNOB_R, SHAFT_ROW, SHAFT_R = 145, 37, 152, 17
# The knob's silhouette edges as traced; a cylinder across the head shows its back half further right.
SHAFT_COLS, KNOB_COLS = (318, 380), (380, 401)

# The heater block and nozzle, centred under the shroud at their depth.
BLOCK_HALF, BLOCK_ROWS, BLOCK_Y = 47.5, (753, 815), (43, 102)
CARTRIDGE_ROW = 790
BRASS_ROWS, BRASS_R, NOZZLE_Y, TIP_ROW = (815, 832), 21, 85, 850
# Duct wings, left half of each front end, traced as it stands at the wing's front depth and set back by it.
WING_Y = (70, 180)
# The duct's bridge between the wings, behind the nozzle.
BRIDGE_HALF, BRIDGE_ROWS, BRIDGE_Y = 61, (815, 836), (110, 180)
WING = [(61, 777), (124, 778), (136, 785), (142, 790), (148, 800), (147, 810), (134, 820), (112, 830), (87, 838), (77, 838), (61, 830)]
# Parts behind the shroud that show past its right side: the carriage block, its screw ear and a side boss.
# The carriage block's deeper upper half, and its lower half down to the chamfer.
REAR_UPPER, REAR_UPPER_Y = (555, 628), (235, 315)
REAR = [(120, 628), (120, 730), (102, 760)]
REAR_Y = (235, 262)
EAR = (126, 540, 26, 300)  # half, row, radius, depth
REAR_KNOB = (699, 20, 265, 138)  # row, radius, depth, outer half-width

# Depths behind the shroud's front, in px.
SHROUD_DEPTH, FUNNEL_DEPTH = 235, 120
BMG_FRONT, BMG_DEPTH, LEVER_FRONT, LEVER_DEPTH = 10, 210, 6, 35

# Render colors read off the CAD view.
FACE, SIDE, WING_GREEN, LIP = "#479800", "#449000", "#52ae00", "#6ed512"
WELL, BLADE, HUB, MARK, OUTLINE = "#252525", "#3a3a3a", "#272727", "#0d1c00", "#050505"
SCREW, SOCKET = "#0b0b0a", "#3a3a3a"
BMG_FACE, BMG_SIDE, BADGE_FACE, BONDTECH = "#2d2d2d", "#222222", "#2a2a2a", "#b8452a"
LEVER_FACE, LEVER_LIT, LEVER_SIDE, SHAFT, KNOB = "#303030", "#b8b8b8", "#424242", "#585858", "#2c2c2c"
BLOCK, BRASS, KNOB_DARK, REAR_DARK = "#8b8b8b", "#8f6c08", "#292929", "#1c1c1c"

TIP = (0.0, _y(NOZZLE_Y), (BASE_ROW - TIP_ROW) * PX)
ENTRY = (_col(CAP[0], 0, BMG_FRONT + BMG_PLATE / 2)[0], _y(BMG_FRONT + BMG_PLATE / 2), _px(0, CAP[2])[1])


def _rear(d):
    """The carriage block behind the shroud, its screw ear and the boss on its right side."""
    upper = mirror_half([(0, REAR_UPPER[0]), (120, REAR_UPPER[0]), (120, REAR_UPPER[1]), (0, REAR_UPPER[1])])
    d.solid(upper, _y(REAR_UPPER_Y[0]), _y(REAR_UPPER_Y[1]), REAR_DARK, amb=0.8, dif=0.3, spec=0.05)
    block = mirror_half([(0, REAR[0][1])] + REAR + [(0, REAR[-1][1])])
    d.solid(block, _y(REAR_Y[0]), _y(REAR_Y[1]), REAR_DARK, amb=0.8, dif=0.3, spec=0.05)
    # The screw ear: a round lug standing out of the block's right side, a hex hole through it.
    half, row, r, depth = EAR
    x, z = _px(half, row)
    with d.scene.painted("main"):
        d.solid(circle(x, z, r * PX, 20), _y(depth - 15), _y(depth), SIDE, amb=0.7, dif=0.5, spec=0.1)
    d.disc(x, z, r * 0.5 * PX, _y(depth - 15) - 0.001, REAR_DARK, sides=6)
    row, r, depth, out = REAR_KNOB
    db._cylinder_x(d, _y(depth), _px(0, row)[1], r * PX, 120 * PX, out * PX, KNOB_DARK, SOCKET, n=16)


def _bmg(d):
    outline = [_col(c, r) for c, r in BMG]
    back = _y(BMG_FRONT + BMG_DEPTH)
    x0, x1 = _col(45, 0)[0], _col(287, 0)[0]
    (z_top, z_low), z_foot = (_px(0, r)[1] for r in BMG_SLOPE), _px(0, BMG[0][1])[1]
    body = [(_col(95, 0)[0], z_foot), (x1, z_foot), (x1, z_low), (x0, z_low)]
    d.solid(body, _y(BMG_FRONT + BMG_PLATE), back, BMG_SIDE, amb=0.8, dif=0.3, spec=0.05)
    plate_back = _y(BMG_FRONT + BMG_PLATE)
    d.facet([(x0, plate_back, z_top), (x1, plate_back, z_top), (x1, back, z_low), (x0, back, z_low)], BMG_SIDE, amb=0.8, dif=0.3, spec=0.05)
    d.facet([(x1, plate_back, z_top), (x1, back, z_low), (x1, plate_back, z_low)], BMG_SIDE, amb=0.8, dif=0.3, spec=0.05)
    d.solid(outline, _y(BMG_FRONT), plate_back, BMG_SIDE, amb=0.8, dif=0.3, spec=0.05)
    _front(d, outline, _y(BMG_FRONT) - 0.0005, BMG_FACE, OUTLINE)
    col, foot, top, r = CAP
    d.tube(ENTRY[0], ENTRY[1], _px(0, foot)[1], _px(0, top)[1], r * PX, "#1a1a1a")
    y = _y(BMG_FRONT) - 0.001
    if d.detail:
        _front(d, [_col(c, r) for c, r in BADGE], y, BADGE_FACE, OUTLINE)
        cx, cz = _col(*LOGO)
        d.disc(cx, cz, 11 * PX, y - 0.0005, BONDTECH, sides=16)
        d.disc(cx, cz, 6 * PX, y - 0.001, BADGE_FACE, sides=12)
    for c, r in BMG_SCREWS:
        cx, cz = _col(c, r)
        d.disc(cx, cz, 14 * PX, y, SCREW, sides=16)
        if d.detail:
            d.disc(cx, cz, 6 * PX, y - 0.0005, SOCKET, sides=6)


def _lever(d):
    outline = [_col(c, r) for c, r in LEVER]
    d.solid(outline, _y(LEVER_FRONT), _y(LEVER_FRONT + LEVER_DEPTH), LEVER_SIDE, amb=0.85, dif=0.3, spec=0.1)
    _front(d, outline, _y(LEVER_FRONT) - 0.0005, LEVER_FACE, OUTLINE)
    _front(d, [_col(c, r) for c, r in LEVER_BEVEL], _y(LEVER_FRONT) - 0.001, LEVER_LIT)
    cy, cz = _y(LEVER_FRONT + LEVER_DEPTH / 2), _col(0, KNOB_ROW)[1]
    mid = LEVER_FRONT + LEVER_DEPTH / 2
    x0 = _col(SHAFT_COLS[0], 0, mid)[0]
    x1 = _col(KNOB_COLS[0], 0, mid - KNOB_R)[0]
    x2 = _col(KNOB_COLS[1], 0, mid + KNOB_R)[0]
    db._cylinder_x(d, cy, _col(0, SHAFT_ROW)[1], SHAFT_R * PX, x0, x1, SHAFT, SHAFT, n=12)
    db._cylinder_x(d, cy, cz, KNOB_R * PX, x1, x2, KNOB, "#3a3a3a", n=24)


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], _px(0, BRASS_ROWS[1])[1], r_top=12 * PX, r_tip=4 * PX, z_tip=TIP[2])
    d.tube(0.0, _y(NOZZLE_Y), _px(0, BRASS_ROWS[1])[1], _px(0, BRASS_ROWS[0])[1], BRASS_R * PX, BRASS)
    block = mirror_half([(0, BLOCK_ROWS[0]), (BLOCK_HALF, BLOCK_ROWS[0]), (BLOCK_HALF, BLOCK_ROWS[1]), (0, BLOCK_ROWS[1])])
    d.solid(block, _y(BLOCK_Y[0]), _y(BLOCK_Y[1]), BLOCK, amb=0.75, dif=0.35, spec=0.1)
    if d.detail:
        z = _px(0, CARTRIDGE_ROW)[1]
        d.scene.line([(-BLOCK_HALF * PX, _y(BLOCK_Y[0]) - 0.001, z), (BLOCK_HALF * PX, _y(BLOCK_Y[0]) - 0.001, z)], "#505050", 3 * PX)
    db._cylinder_x(d, _y(sum(BLOCK_Y) / 2), _px(0, CARTRIDGE_ROW)[1], 10 * PX, BLOCK_HALF * PX, (BLOCK_HALF + 8) * PX, "#c8c8c8", "#9a9a9a", n=12)


def _bridge(d):
    outline = mirror_half([(0, BRIDGE_ROWS[0]), (BRIDGE_HALF, BRIDGE_ROWS[0]), (BRIDGE_HALF, BRIDGE_ROWS[1]), (0, BRIDGE_ROWS[1])])
    with d.scene.painted("main"):
        d.solid(outline, _y(BRIDGE_Y[0]), _y(BRIDGE_Y[1]), SIDE, amb=0.6, dif=0.45, spec=0.1)


def _wings(d):
    left = [_px(-h, r) for h, r in WING]
    for s in (-1, 1):
        outline = [(s * -x, z) for x, z in left] if s > 0 else left
        with d.scene.painted("main"):
            d.solid(outline, _y(WING_Y[0]), _y(WING_Y[1]), WING_GREEN, bevel=_y(6), amb=0.6, dif=0.45, spec=0.15)


def _funnel(d):
    outline = mirror_half(FUNNEL + [(0, FUNNEL[-1][1])])
    with d.scene.painted("main"):
        d.solid(outline, _y(5), _y(FUNNEL_DEPTH), SIDE, amb=0.6, dif=0.45, spec=0.1)


def _shroud(d):
    outline = mirror_half(SHROUD + [(0, SHROUD[-1][1])])
    fz = _px(0, FAN_ROW)[1]
    with d.scene.painted("main"):
        low = mirror_half([(0, BODY_LOW[0][1])] + BODY_LOW + [(0, BODY_LOW[-1][1])])
        d.solid(low, _y(BODY_LOW_Y[0]), _y(BODY_LOW_Y[1]), SIDE, amb=0.7, dif=0.5, spec=0.1)
        top = mirror_half([(0, BODY_TOP[0][1])] + BODY_TOP + [(0, BODY_TOP[-1][1])])
        d.solid(top, _y(BODY_TOP_Y[0]), _y(BODY_TOP_Y[1]), SIDE, amb=0.7, dif=0.5, spec=0.1)
        d.solid(outline, 0.0, _y(BEZEL_DEPTH), SIDE, amb=0.7, dif=0.5, spec=0.1)
        _front(d, outline, -0.0005, FACE, OUTLINE)
        d.disc(0.0, fz, FAN_RING * PX, -0.001, OUTLINE, sides=48)
        d.disc(0.0, fz, FAN_LIP * PX, -0.0012, LIP, sides=48)
    # The fan sits back in its bezel: a dark well, curved blades from the hub to the rim, a large hub.
    d.disc(0.0, fz, FAN_BORE * PX, -0.0015, WELL, sides=48, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for i in range(BLADES):
            t = 2 * math.pi * i / BLADES + 0.3
            pts = []
            for k, s in ((FAN_HUB / FAN_BORE, 0.0), (0.8, 0.16), (0.97, 0.3), (0.97, 0.62), (0.8, 0.5), (FAN_HUB / FAN_BORE, 0.38)):
                pts.append((FAN_BORE * PX * k * math.cos(t + s), -0.002, fz + FAN_BORE * PX * k * math.sin(t + s)))
            d.scene.poly(pts, BLADE, stroke="#111111", sw=2 * PX)
    d.disc(0.0, fz, FAN_HUB * PX, -0.0025, HUB, sides=40, amb=0.85, dif=0.3, spec=0.05)
    if d.detail:
        d.scene.poly([(x, -0.0027, z) for x, z in circle(0.0, fz, FAN_HUB * PX, 40)], HUB, stroke=OUTLINE, sw=2.5 * PX)
    # Screw bosses at the fan's corners.
    for row in SCREW_ROWS:
        for s in (-1, 1):
            x, z = s * SCREW_HALF * PX, _px(0, row)[1]
            if d.detail:
                d.disc(x, z, (BOSS_R + 2) * PX, -0.002, OUTLINE, sides=20)
                with d.scene.painted("main"):
                    d.disc(x, z, BOSS_R * PX, -0.0022, FACE, sides=20)
            d.disc(x, z, SCREW_R * PX, -0.0025, SCREW, sides=16)
            if d.detail:
                d.disc(x, z, 5 * PX, -0.003, SOCKET, sides=6)
    # The diamond boss above the fan: a raised diamond ringed by a groove, a second groove inside.
    _, dz = _px(0, DIAMOND_ROW)
    for r, color, painted in ((DIAMOND_R, MARK, False), (DIAMOND_R - 5, FACE, True), (DIAMOND_R - 12, MARK, False), (DIAMOND_R - 16, FACE, True)):
        if not d.detail and r < DIAMOND_R - 5:
            break
        rr = r * PX
        pts = [(0.0, -0.002, dz + rr), (rr, -0.002, dz), (0.0, -0.002, dz - rr), (-rr, -0.002, dz)]
        if painted:
            with d.scene.painted("main"):
                d.scene.poly(pts, color)
        else:
            d.scene.poly(pts, color)
    # Slanted vents in the right side.
    if d.detail:
        x = 120 * PX + 0.001
        for (y0, r0), (y1, r1) in VENTS:
            z0, z1 = _px(0, r0)[1], _px(0, r1)[1]
            w = _y(VENT_W) / 2
            d.scene.poly([(x, _y(y0) - w, z0), (x, _y(y0) + w, z0), (x, _y(y1) + w, z1), (x, _y(y1) - w, z1)], MARK)


def _side_knobs(d):
    for row, r in SIDE_KNOBS:
        z = _px(0, row)[1]
        db._cylinder_x(d, _y(KNOB_Y), z, r * PX, 120 * PX, KNOB_OUT * PX, KNOB_DARK, SOCKET, n=14)
        for a, b in zip(circle(_y(KNOB_Y), z, r * PX, 14), circle(_y(KNOB_Y), z, r * PX, 14)[1:] + circle(_y(KNOB_Y), z, r * PX, 14)[:1]):
            d.facet([(-120 * PX, a[0], a[1]), (-KNOB_OUT * PX, a[0], a[1]), (-KNOB_OUT * PX, b[0], b[1]), (-120 * PX, b[0], b[1])], KNOB_DARK)
        d.facet([(-KNOB_OUT * PX, y, z2) for y, z2 in circle(_y(KNOB_Y), z, r * PX, 14)], SOCKET)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _rear(d)
    _bmg(d)
    _lever(d)
    _bridge(d)
    _wings(d)
    _hotend(d)
    _funnel(d)
    _shroud(d)
    _side_knobs(d)


HEAD = HeadDef("eva", "EVA", draw_art, TIP, entry=ENTRY, size=1.29)
