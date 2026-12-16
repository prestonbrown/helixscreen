# SPDX-License-Identifier: GPL-3.0-or-later
"""EVA 2.4 with its standard front shroud and a BMG extruder: a green octagonal shroud round a 4010 hotend fan with a
large hub, a diamond boss above the fan, a screw boss at each fan corner and slanted vents in its right side; two duct
wings either side of the heater block and nozzle below; and the black BMG standing on the shroud, with its chamfered
corner, logo plate, idler lever up its right side and tension knob out to the right.

The shroud, fan, wings and the parts behind them are traced off the line edges of the EVA 2.4.2 CAD render of the BMG
build (docs/assets/ALL.png in EVA-3D/eva-main, the top row's right-hand head, cropped at 1820,20). That render is a
perspective view, so it places nothing in depth. The BMG, its lever and knob, the heater block and nozzle are measured
in millimetres off the EVA 2.4 BMG assembly itself (the Onshape document the EVA 2.4.2 BMG page links), rendered square
on from the front, side and top, and set on the trace by the shroud they share: its centre, its top and its front face.
The BMG's front plate stands 14.4 mm behind the shroud's front, its foot 4.2 mm below the shroud's top, and the filament
runs straight down from its inlet to the nozzle. The printed parts take the owner's color as main.
"""
import math

from ..head import Drawing, HeadDef, circle
from . import dragonburner as db

# One px of the trace in head units; the head's drawn size comes from HEAD.size, not from this scale.
PX = 1.0 / (127.9 * 6.0)
CENTER, BASE_ROW = 170, 840  # the shroud's centre column, and the duct wings' underside


def _px(half, row):
    """A point given as its distance from the centre column and its row, in head units."""
    return (half * PX, (BASE_ROW - row) * PX)


def _y(px):
    return px * PX


# Millimetres off the assembly, placed on the trace by the shroud: its centre (x -0.5 mm) on CENTER, its top
# (z 87.7 mm) on row 420 and its front face (y -42.6 mm) at depth 0, at 5.33 px to the millimetre (the shroud's 45 mm
# across its 240 px).
MM, MM_X, MM_TOP, MM_FRONT, SHROUD_TOP_ROW = 5.33, -0.5, 87.7, -42.6, 420


def _mm(x, z):
    """A point given in the assembly's millimetres, across and up."""
    return _px((x - MM_X) * MM, SHROUD_TOP_ROW + (MM_TOP - z) * MM)


def _dmm(y):
    """A depth given in the assembly's millimetres, front to back."""
    return _y((y - MM_FRONT) * MM)


def mirror_half(left):
    """A symmetric outline from its traced left half, listed top to bottom as (half, row)."""
    right = [_px(h, r) for h, r in left]
    return [(-x, z) for x, z in right] + [(x, z) for x, z in reversed(right) if x != 0]


def _front(d, pts, y, color, stroke=None):
    d.scene.poly([(x, y, z) for x, z in pts], color, stroke=stroke if d.detail else None, sw=2.5 * PX)


# Shroud front, left half, top to bottom: the top edge's corner, the chamfer to the side, the side, the bottom chamfer.
SHROUD = [(52, 420), (80, 452), (98, 470), (107, 490), (114, 510), (120, 530), (120, 720), (111, 730), (90, 740), (82, 745)]
# Behind the front bezel the shroud is square-topped, and its lower back reaches further down than the bezel.
BODY_TOP, BODY_TOP_Y = [(85, 438), (105, 455), (120, 490), (120, 720)], (30, 235)
BODY_LOW, BODY_LOW_Y = [(120, 700), (120, 735), (108, 760), (89, 770), (60, 776)], (120, 235)
BEZEL_DEPTH = 40
FAN_ROW, FAN_RING, FAN_LIP, FAN_BORE, FAN_HUB, BLADES = 617.5, 118, 115, 110, 70, 7
SCREW_HALF, SCREW_ROWS, BOSS_R, SCREW_R = 98, (521.5, 709), 19, 11
DIAMOND_ROW, DIAMOND_R = 461, 30
# Slanted vents in the right side, each as (depth, row) at its two ends.
VENTS = [((132, 510), (94, 545)), ((79, 552), (59, 585)), ((50, 597), (29, 617))]
VENT_W = 16
# Round bosses on the left and right sides near the front, as (row, radius); they stand out to KNOB_OUT.
SIDE_KNOBS, KNOB_OUT, KNOB_Y = [(634, 19), (681, 16)], 137, 20

# The BMG in the assembly's millimetres. Its front plate, as (x, z): the left side, the chamfered top left, the top and
# its small right chamfer, down to its foot behind the shroud's top. The body runs back square from it.
BMG = [(-25.9, 83.5), (-25.9, 121.25), (-12.75, 134.4), (-6.75, 136.75), (12.5, 136.75), (16.0, 133.25), (16.0, 83.5)]
BMG_Y = (-28.25, 4.85)
CAP = (-0.7, -17.65, 139.85, 3.55)  # x, y, top and radius of the filament inlet on top
BMG_SCREWS, SCREW_HEAD, SCREW_HEX = [(-20.4, 119.4), (-20.4, 88.5), (10.6, 88.5)], 3.2, 1.6
BADGE = [(-22.65, 108.25), (-15.75, 110.0), (5.85, 110.0), (12.75, 108.25), (12.75, 99.4), (5.85, 97.65), (-15.75, 97.65), (-22.65, 99.4)]
LOGO, LOGO_R = (-17.75, 103.75), 3.0
# The idler lever: a slab up the body's right side, x 14.25 to 18.75, its side outline as (y, z).
LEVER_X = (14.25, 18.75)
LEVER = [(-23.75, 102.75), (-3.75, 102.75), (-8.0, 154.0), (-9.0, 155.5), (-18.25, 155.5), (-19.25, 154.0)]
# The tension screw across the head through the lever: its collar, shaft and knob, as (x0, x1, radius), on one axis.
KNOB_AXIS = (-13.75, 131.85)  # y, z
COLLAR, SHAFT, KNOB = (18.75, 20.25, 3.6), (20.25, 29.75, 2.9), (29.75, 32.25, 6.1)
# The printed mount's right wall, beside the body behind the lever and falling away over the motor: x span, side
# outline as (y, z), and its two screw holes.
MOUNT_X = (16.0, 21.25)
MOUNT = [(-7.75, 83.0), (28.0, 83.0), (4.85, 123.0), (-7.75, 120.0)]
MOUNT_HOLES, MOUNT_HOLE_R = [(12.2, 105.5), (12.2, 95.0)], 1.6
# The stepper behind the BMG: x, y and z spans.
MOTOR = ((-26.0, 16.0), (7.0, 32.5), (83.0, 125.0))

# The heater block (its x and y in the assembly's millimetres), and the nozzle under the BMG's inlet.
BLOCK_X, BLOCK_ROWS, BLOCK_Y = (-13.0, 10.8), (753, 815), (-21.75, -12.0)
CARTRIDGE_ROW = 790
BRASS_ROWS, BRASS_R, TIP_ROW = (815, 832), 21, 850
# Duct wings, left half of each front end, traced as it stands at the wing's front depth and set back by it.
WING_Y = (99, 230)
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

# Render colors read off the CAD view.
FACE, SIDE, WING_GREEN, LIP = "#479800", "#449000", "#52ae00", "#6ed512"
WELL, BLADE, HUB, MARK, OUTLINE = "#252525", "#3a3a3a", "#272727", "#0d1c00", "#050505"
SCREW, SOCKET = "#0b0b0a", "#3a3a3a"
BMG_FACE, BMG_SIDE, BADGE_FACE, BONDTECH = "#2d2d2d", "#222222", "#2a2a2a", "#b8452a"
LEVER_FACE, LEVER_SIDE, SHAFT_COLOR, KNOB_COLOR = "#303030", "#424242", "#9a9a9a", "#2c2c2c"
BLOCK, BRASS, KNOB_DARK, REAR_DARK = "#8b8b8b", "#8f6c08", "#292929", "#1c1c1c"

TIP = (_mm(CAP[0], 0)[0], _dmm(CAP[1]), (BASE_ROW - TIP_ROW) * PX)
ENTRY = (TIP[0], TIP[1], _mm(0, CAP[2])[1])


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


def _slab_x(d, outline, x0, x1, color, face):
    """An outline in the (y, z) plane run across the head from x0 to x1: its edges, then its outer face at x1."""
    pts = outline if sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(outline, outline[1:] + outline[:1])) > 0 else outline[::-1]
    for a, b in zip(pts, pts[1:] + pts[:1]):
        # The edge's outward normal in (y, z); only edges turned towards the camera are drawn.
        n = (0.0, b[1] - a[1], -(b[0] - a[0]))
        if sum(p * q for p, q in zip(n, d.camera.view)) > 0:
            d.facet([(x0, a[0], a[1]), (x1, a[0], a[1]), (x1, b[0], b[1]), (x0, b[0], b[1])], color, amb=0.8, dif=0.3, spec=0.05)
    d.facet([(x1, y, z) for y, z in pts], face, amb=0.85, dif=0.3, spec=0.1)


def _motor(d):
    (x0, x1), (y0, y1), (z0, z1) = MOTOR
    (a, b), (c, e) = _mm(x0, z0), _mm(x1, z1)
    d.solid([(a, b), (c, b), (c, e), (a, e)], _dmm(y0), _dmm(y1), REAR_DARK, amb=0.8, dif=0.3, spec=0.05)


def _mount(d):
    x0, x1 = (_mm(x, 0)[0] for x in MOUNT_X)
    _slab_x(d, [(_dmm(y), _mm(0, z)[1]) for y, z in MOUNT], x0, x1, BMG_SIDE, BMG_SIDE)
    if d.detail:
        for y, z in MOUNT_HOLES:
            ring = circle(_dmm(y), _mm(0, z)[1], MOUNT_HOLE_R * MM * PX, 12)
            d.scene.poly([(x1 + 0.0005, cy, cz) for cy, cz in ring], SCREW, stroke=OUTLINE, sw=1.5 * PX)


def _bmg(d):
    outline = [_mm(x, z) for x, z in BMG]
    y0, y1 = (_dmm(y) for y in BMG_Y)
    d.solid(outline, y0, y1, BMG_SIDE, amb=0.8, dif=0.3, spec=0.05)
    _front(d, outline, y0 - 0.0005, BMG_FACE, OUTLINE)
    x, y, top, r = CAP
    d.tube(ENTRY[0], ENTRY[1], _mm(0, BMG[3][1])[1], _mm(0, top)[1], r * MM * PX, "#1a1a1a")
    y = y0 - 0.001
    if d.detail:
        _front(d, [_mm(*p) for p in BADGE], y, BADGE_FACE, OUTLINE)
        cx, cz = _mm(*LOGO)
        d.disc(cx, cz, LOGO_R * MM * PX, y - 0.0005, BONDTECH, sides=16)
        d.disc(cx, cz, LOGO_R * 0.5 * MM * PX, y - 0.001, BADGE_FACE, sides=12)
    for p in BMG_SCREWS:
        cx, cz = _mm(*p)
        d.disc(cx, cz, SCREW_HEAD * MM * PX, y, SCREW, sides=16)
        if d.detail:
            d.disc(cx, cz, SCREW_HEX * MM * PX, y - 0.0005, SOCKET, sides=6)


def _lever(d):
    x0, x1 = (_mm(x, 0)[0] for x in LEVER_X)
    _slab_x(d, [(_dmm(y), _mm(0, z)[1]) for y, z in LEVER], x0, x1, LEVER_SIDE, LEVER_FACE)
    cy, cz = _dmm(KNOB_AXIS[0]), _mm(0, KNOB_AXIS[1])[1]
    for (a, b, r), color, cap in ((COLLAR, SHAFT_COLOR, SHAFT_COLOR), (SHAFT, SHAFT_COLOR, SHAFT_COLOR), (KNOB, KNOB_COLOR, "#3a3a3a")):
        db._cylinder_x(d, cy, cz, r * MM * PX, _mm(a, 0)[0], _mm(b, 0)[0], color, cap, n=24 if r > 5 else 12)


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], _px(0, BRASS_ROWS[1])[1], r_top=12 * PX, r_tip=4 * PX, z_tip=TIP[2])
    d.tube(TIP[0], TIP[1], _px(0, BRASS_ROWS[1])[1], _px(0, BRASS_ROWS[0])[1], BRASS_R * PX, BRASS)
    (x0, _), (x1, _) = _mm(BLOCK_X[0], 0), _mm(BLOCK_X[1], 0)
    z0, z1 = _px(0, BLOCK_ROWS[0])[1], _px(0, BLOCK_ROWS[1])[1]
    y0, y1 = _dmm(BLOCK_Y[0]), _dmm(BLOCK_Y[1])
    d.solid([(x0, z0), (x1, z0), (x1, z1), (x0, z1)], y0, y1, BLOCK, amb=0.75, dif=0.35, spec=0.1)
    if d.detail:
        z = _px(0, CARTRIDGE_ROW)[1]
        d.scene.line([(x0, y0 - 0.001, z), (x1, y0 - 0.001, z)], "#505050", 3 * PX)
    db._cylinder_x(d, (y0 + y1) / 2, _px(0, CARTRIDGE_ROW)[1], 10 * PX, x1, x1 + 8 * PX, "#c8c8c8", "#9a9a9a", n=12)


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


def _shroud_body(d):
    """The shroud's body behind its front bezel, which the BMG stands on."""
    with d.scene.painted("main"):
        low = mirror_half([(0, BODY_LOW[0][1])] + BODY_LOW + [(0, BODY_LOW[-1][1])])
        d.solid(low, _y(BODY_LOW_Y[0]), _y(BODY_LOW_Y[1]), SIDE, amb=0.7, dif=0.5, spec=0.1)
        top = mirror_half([(0, BODY_TOP[0][1])] + BODY_TOP + [(0, BODY_TOP[-1][1])])
        d.solid(top, _y(BODY_TOP_Y[0]), _y(BODY_TOP_Y[1]), SIDE, amb=0.7, dif=0.5, spec=0.1)


def _shroud(d):
    outline = mirror_half(SHROUD + [(0, SHROUD[-1][1])])
    fz = _px(0, FAN_ROW)[1]
    with d.scene.painted("main"):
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
    _shroud_body(d)
    _motor(d)
    _bmg(d)
    _mount(d)
    _lever(d)
    _bridge(d)
    _wings(d)
    _hotend(d)
    _shroud(d)
    _side_knobs(d)


HEAD = HeadDef("eva", "EVA", draw_art, TIP, entry=ENTRY, size=1.29)
