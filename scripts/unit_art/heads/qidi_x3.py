# SPDX-License-Identifier: GPL-3.0-or-later
"""Qidi X-Plus 3, X-Smart 3 and X-Max 3: the stock head, a silver sheet-metal front cover over a silver-white shell.
The cover carries a round grille in its upper middle (six dark slots around a solid centre, split by six spokes),
four curved slots on a wider circle, a small round hole between each pair of them, and plain metal below. Its
lower corners chamfer in to a silver bracket that bends forward under it, with a notch at the bottom center where
the nozzle sits. The top is open over the hotend and the right side carries vent slots.

The outline is measured in pixels off a straight-on photo of the head (855 x 1083) whose own cover is a printed
replacement; its outline, bracket and depth agree with the stock X-Max 3 photos (the bracket is 0.68 of the
front's width in both, the chamfer 0.16 and the bracket 0.23 of it tall), so only its face is left out. That photo
is taken a little from above, so rows are stretched by 429/423 from the front's top edge (`_row`), and the strip
of top face above that edge is left out. The front face runs from column 226 to 846, so columns are read against
its centre, 536. The shell is mirror-symmetric, so the outline is written as half-widths and mirrored; where the
two sides read differently (the bracket shows 204 left and 219 right) the half-width is their mean.

The cover's face comes from a straight-on close-up of a stock X-Max 3, its front 303 px wide, scaled by 620/303
onto these units. Its grille is centred on the same point as the shroud's fan behind it. The curved slots and the
holes are not mirror-symmetric: each set repeats every quarter turn, the slots centred at 32 degrees above the
right-hand horizontal plus multiples of 90, the holes at 75 plus multiples of 90. The hole at 255 lies under the
warning label in every stock photo, so only the three that show are drawn. The label is not drawn.
"""
import math

from ..head import Drawing, HeadDef, rounded

FRONT_TOP = 38  # the front's top edge, under the strip of top face the photo's tilt shows
STRETCH = 429 / 423


def _row(row):
    """A photo row with the camera's downward tilt taken out."""
    return FRONT_TOP + (row - FRONT_TOP) * STRETCH


BASE_ROW = _row(955)  # the bracket's lower edge
PX = 1.0 / (BASE_ROW - FRONT_TOP)


def _px(half, row):
    """A point given as its distance from the centre line and its photo row."""
    return (half * PX, (BASE_ROW - _row(row)) * PX)


def _y(px):
    return px * PX


def mirror_half(left):
    """A symmetric outline from its left half, listed top to bottom as (half, row), half counted outward."""
    pts = [_px(-h, r) for h, r in left]
    return pts + [(-x, z) for x, z in reversed(pts) if x != 0]


HALF = 310
CORNER_R = 14
# The shell's left half: the top edge, the side, the chamfer in to the bracket's width.
SHELL = [(0, FRONT_TOP), (HALF, FRONT_TOP), (HALF, 718), (219, 815), (211, 835), (0, 835)]
# The bracket: a plate under the shell, its lower lips either side of the notch.
BRACKET_HALF, BRACKET_ROWS = 211, (835, 955)
NOTCH_HALF, NOTCH_TOP = 73, 922
# The bracket's front in the photo's light, top to bottom: flat, then bending forward and away from the light.
BRACKET_BANDS = [(835, 866, "#eceeed"), (866, 878, "#d3d5d4"), (878, 890, "#b2b4b3"), (890, 922, "#959796"), (922, 955, "#a8aaa9")]

# The cover's grille: six slots between an inner and an outer circle, split by spokes of constant width.
GRILLE_ROW, GRILLE_IN, GRILLE_OUT, SPOKE_W, GRILLE_SLOTS = 394, 120, 182, 28, 6
# The curved slots (centre radius, width, first centre angle, span in degrees; one every quarter turn) and the holes.
ARC_R, ARC_W, ARC_FIRST, ARC_SPAN = 268, 18, 32, 38
HOLE_R, HOLE_SIZE, HOLE_ANGLES = 261, 13, (75, 165, 345)

DEPTH = 440
# The top opening over the hotend, and the vent slots in the right side.
OPENING_HALF, OPENING_Y = 200, (70, 330)
VENT_ROWS, VENT_W, VENT_FIRST, VENT_PITCH, VENTS = (190, 520), 22, 110, 60, 5

# Photo colors.
SHELL_FRONT, SHELL_SIDE = "#eceeed", "#d4d4d4"
SLOT, ARC_SLOT, HOLE = "#141518", "#5c5f63", "#3c3e42"
OPENING, VENT = "#1f2023", "#2a2b2e"

# The nozzle hangs in the bracket's notch, about 4 mm below its lips.
TIP_ROW, TIP_DEPTH = 995, 40
TIP = (0.0, _y(TIP_DEPTH), (BASE_ROW - _row(TIP_ROW)) * PX)
ENTRY = (0.0, _y(200), (BASE_ROW - FRONT_TOP) * PX)


def _shell(d):
    outline = mirror_half(SHELL)
    if d.detail:
        outline = rounded(outline, CORNER_R * PX)
    d.solid(outline, 0.0, _y(DEPTH), SHELL_SIDE, bevel=_y(CORNER_R), amb=0.85, dif=0.3, spec=0.0)
    d.scene.poly([(x, -0.0005, z) for x, z in outline], SHELL_FRONT)
    # The top opening and the fitting inside it.
    z_top = (BASE_ROW - FRONT_TOP) * PX
    hole = [(-OPENING_HALF * PX, _y(OPENING_Y[0])), (OPENING_HALF * PX, _y(OPENING_Y[0])),
            (OPENING_HALF * PX, _y(OPENING_Y[1])), (-OPENING_HALF * PX, _y(OPENING_Y[1]))]
    d.scene.poly([(x, y, z_top + 0.001) for x, y in hole], OPENING)
    d.collet(ENTRY[0], ENTRY[1], z_top - 0.03)
    # The vent slots in the right side.
    if d.detail:
        x = HALF * PX + 0.001
        z0, z1 = _px(0, VENT_ROWS[1])[1], _px(0, VENT_ROWS[0])[1]
        for k in range(VENTS):
            y0 = _y(VENT_FIRST + k * VENT_PITCH)
            d.scene.poly([(x, y0, z0), (x, y0 + _y(VENT_W), z0), (x, y0 + _y(VENT_W), z1), (x, y0, z1)], VENT)


def _bracket(d):
    outline = mirror_half([(0, BRACKET_ROWS[0]), (BRACKET_HALF, BRACKET_ROWS[0]), (BRACKET_HALF, BRACKET_ROWS[1]),
                           (NOTCH_HALF, BRACKET_ROWS[1]), (NOTCH_HALF, NOTCH_TOP), (0, NOTCH_TOP)])
    d.solid(outline, _y(-6), _y(70), "#b8babb", amb=0.8, dif=0.35, spec=0.2)
    for r0, r1, color in BRACKET_BANDS:
        for lo, hi in ((-BRACKET_HALF, BRACKET_HALF),) if r1 <= NOTCH_TOP else ((-BRACKET_HALF, -NOTCH_HALF), (NOTCH_HALF, BRACKET_HALF)):
            pts = [_px(lo, r1), _px(hi, r1), _px(hi, r0), _px(lo, r0)]
            d.scene.poly([(x, _y(-6) - 0.0005, z) for x, z in pts], color)


def _ring_point(cz, r, deg):
    t = math.radians(deg)
    return (r * PX * math.cos(t), cz + r * PX * math.sin(t))


def _grille(d, cz, y):
    pitch = 360 / GRILLE_SLOTS
    for k in range(GRILLE_SLOTS):
        mid = 90 + k * pitch
        edge = []
        for r in (GRILLE_OUT, GRILLE_IN):
            # A spoke's edge is a straight line, so the slot's corner angle narrows at the smaller radius.
            inset = math.degrees(math.asin(SPOKE_W / 2 / r))
            a0, a1 = mid - pitch / 2 + inset, mid + pitch / 2 - inset
            steps = [a0 + (a1 - a0) * i / 8 for i in range(9)]
            edge += [_ring_point(cz, r, a) for a in (steps if r == GRILLE_OUT else reversed(steps))]
        d.scene.poly([(x, y, z) for x, z in edge], SLOT)


def _arc_slot(d, cz, y, mid):
    a0, a1 = mid - ARC_SPAN / 2, mid + ARC_SPAN / 2
    half = ARC_W / 2
    pts = [_ring_point(cz, ARC_R + half, a0 + (a1 - a0) * i / 10) for i in range(11)]
    end = _ring_point(cz, ARC_R, a1)
    pts += [(end[0] + half * PX * math.cos(math.radians(a1 + t)), end[1] + half * PX * math.sin(math.radians(a1 + t)))
            for t in range(30, 180, 30)]
    pts += [_ring_point(cz, ARC_R - half, a1 - (a1 - a0) * i / 10) for i in range(11)]
    start = _ring_point(cz, ARC_R, a0)
    pts += [(start[0] + half * PX * math.cos(math.radians(a0 + 180 + t)),
             start[1] + half * PX * math.sin(math.radians(a0 + 180 + t))) for t in range(30, 180, 30)]
    d.scene.poly([(x, y, z) for x, z in pts], ARC_SLOT)


def _cover(d):
    cz = _px(0, GRILLE_ROW)[1]
    y = -0.001
    _grille(d, cz, y)
    if d.detail:
        for k in range(4):
            _arc_slot(d, cz, y, ARC_FIRST + 90 * k)
        for deg in HOLE_ANGLES:
            x, z = _ring_point(cz, HOLE_R, deg)
            d.disc(x, z, HOLE_SIZE * PX, y, HOLE, amb=0.9, dif=0.2, spec=0.0)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], _px(0, NOTCH_TOP)[1], r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    _shell(d)
    _bracket(d)
    _cover(d)


HEAD = HeadDef("qidi_x3", "QIDI_X3", draw_art, TIP, entry=ENTRY, size=1.29)
