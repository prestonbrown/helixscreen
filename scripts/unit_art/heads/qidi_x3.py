# SPDX-License-Identifier: GPL-3.0-or-later
"""Qidi X-Plus 3, X-Smart 3 and X-Max 3: a silver-white shell with one large blower in the upper middle of its
front (a gray bezel ring, a dark well of radial blades and a gray rotor with a center hub), its lower corners
chamfered in to a silver bracket that bends forward under it, with a notch at the bottom center where the nozzle
sits. The top is open over the hotend and the right side carries vent slots.

Every vertex is a pixel measured off a straight-on product photo of the head (855 x 1083). That photo is taken a
little from above: the fan's bezel is 423 px tall against 429 px wide, so rows are stretched by 429/423 from the
front's top edge (`_row`), and the strip of top face above that edge is left out. The front face runs from column
226 to 846, so columns are read against its centre, 536. The shell is mirror-symmetric, so the outline is written
as half-widths and mirrored; where the two sides read differently (the bracket shows 204 left and 219 right, the
camera being a little right of centre) the half-width is their mean. The labels are not drawn: under them the
shell is plain. The depth, the top opening and the side vents come from a high three-quarter photo of two heads.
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

# The blower, all centred on one point.
FAN_ROW, BEZEL_R, WELL_R, ROTOR_R, HUB_R = 394, 213, 163, 113, 9
BLADES = 40

DEPTH = 440
# The top opening over the hotend, and the vent slots in the right side.
OPENING_HALF, OPENING_Y = 200, (70, 330)
VENT_ROWS, VENT_W, VENT_FIRST, VENT_PITCH, VENTS = (190, 520), 22, 110, 60, 5

# Photo colors.
SHELL_FRONT, SHELL_SIDE = "#eceeed", "#d4d4d4"
BEZEL, WELL, BLADE, ROTOR, HUB = "#8c9090", "#121216", "#8a8d92", "#7e8285", "#65686f"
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


def _blower(d):
    cz = _px(0, FAN_ROW)[1]
    y = -0.001
    d.disc(0.0, cz, BEZEL_R * PX, y, BEZEL, amb=0.9, dif=0.2, spec=0.0)
    d.disc(0.0, cz, WELL_R * PX, y - 0.001, WELL, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for i in range(BLADES):
            t = 2 * math.pi * i / BLADES
            pts = [(r * PX * math.cos(t), y - 0.0015, cz + r * PX * math.sin(t)) for r in (WELL_R - 30, WELL_R - 8)]
            d.scene.line(pts, BLADE, 4 * PX)
    d.disc(0.0, cz, ROTOR_R * PX, y - 0.002, ROTOR, amb=0.9, dif=0.3, spec=0.05)
    d.disc(0.0, cz, HUB_R * PX, y - 0.0025, HUB, amb=0.9, dif=0.3, spec=0.0)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], _px(0, NOTCH_TOP)[1], r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    _shell(d)
    _bracket(d)
    _blower(d)


HEAD = HeadDef("qidi_x3", "QIDI_X3", draw_art, TIP, entry=ENTRY, size=1.29)
