# SPDX-License-Identifier: GPL-3.0-or-later
"""Prusa MK4: the stock Nextruder. A square gearbox cover framed by a brass plate stands over the hotend fan, the
part-cooling blower's door hangs to the left over its slanted duct, a sloped black cover caps the top and the right
side, and a bare aluminum heater block with a brass nozzle shows below the fan.

Measured in millimetres off Prusa's own front view of the head
(https://www.prusa3d.com/content/wysiwyg/fotky/MK4/redesign/nextruder.jpg) and the assembly guide's photos
(https://help.prusa3d.com/guide/5-nextruder-assembly_434014), x from the hotend fan's centre and z from its lower
edge. The badge printed on the gearbox cover is left off.
"""
from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle, rounded

BLACK, COVER, BRASS = "#2b2c30", "#36373c", "#c9a24b"
STEEL, BLOCK = "#a9acb2", "#c3c6cc"
MM = 1 / 90
TIP = (0.0, 8 * MM, -22 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = -2 * MM, 14 * MM, 112 * MM


def _mm(points):
    return [(x * MM, z * MM) for x, z in points]


def _solid(d, points, y0, y1, color, **kw):
    d.solid(_mm(points), y0 * MM, y1 * MM, color, **kw)


def _face(d, points, y, color, **kw):
    d.face(_mm(points), y * MM, color, **kw)


def _screw(d, x, z, y, r=3.0):
    d.disc(x * MM, z * MM, r * MM, y * MM, STEEL, sides=12)
    if d.detail:
        d.disc(x * MM, z * MM, r * 0.45 * MM, y * MM - 0.002, "#3a3b40", sides=6)


def _body(d):
    """The motor and electronics behind the gearbox and fan."""
    _solid(d, [(-18, -6), (31, -6), (31, 86), (-18, 86)], 12, 46, "#26272b")


def _top_cover(d):
    _solid(d, [(-8, 89), (30, 89), (32, 58), (44, 66), (44, 96), (34, 108), (-4, 108), (-8, 101)], 8, 40, BLACK,
           bevel=1.5 * MM)


def _idler(d):
    """The idler lever and its spring above the gearbox, and the fitting the filament tube enters."""
    _solid(d, rounded([(-30, 89), (-10, 90), (-10, 101), (-30, 98)], 3), 6, 20, BLACK)
    for x in (-25, -15):
        _screw(d, x, 94, 5.5)
    _solid(d, [(-7, 89), (3, 89), (3, ENTRY_Z / MM - COLLET_HEIGHT / MM), (-7, ENTRY_Z / MM - COLLET_HEIGHT / MM)],
           9, 20, BLACK)
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT)
    for x in range(5, 20, 3):
        _solid(d, [(x, 90.5), (x + 1.8, 90.5), (x + 1.8, 99.5), (x, 99.5)], 7, 13, "#8d9097")
    _solid(d, [(20, 91), (24, 91), (24, 99), (20, 99)], 6, 14, STEEL)


def _gearbox(d):
    frame = [(-22, 43), (22, 43), (22, 86), (17, 91.5), (-17, 91.5), (-22, 86)]
    _solid(d, [(-21, 43), (21, 43), (21, 89), (-21, 89)], 12, 24, "#222327")
    _solid(d, frame, 1.5, 12, BRASS)
    cover = [(-19, 44), (19, 44), (19, 83), (15, 87.5), (-15, 87.5), (-19, 83)]
    _solid(d, cover, 0, 4, COVER, bevel=0.8 * MM)
    for x, z in ((-14.5, 80), (14.5, 80), (-14.5, 50), (14.5, 50)):
        _screw(d, x, z, -0.3)


def _hotend_fan(d):
    _solid(d, rounded([(-20, 0), (20, 0), (20, 43), (-20, 43)], 2.5), 0, 14, BLACK, bevel=0.8 * MM)
    d.fan(0.0, 21.5 * MM, 18.5 * MM, -0.002, ring="#101113", blade="#303136", hub="#222327")
    for x, z in ((-16, 37.5), (16, 5.5), (-16, 5.5)):
        _screw(d, x, z, -0.4, r=2.6)


def _blower(d):
    """The blower's door, its open triangles showing the blower's label side, and the duct under it."""
    _solid(d, [(-53, -8), (-21.5, -8), (-21.5, 52), (-50, 52), (-53, 49)], 2, 14, BLACK, bevel=1.0 * MM)
    _face(d, circle(-37, 22, 14, 24), 1.6, "#1b1c1f", amb=0.9, dif=0.2, spec=0.0)
    _face(d, circle(-37, 22, 8, 24), 1.4, "#c9ccd2", amb=0.9, dif=0.2, spec=0.0)
    # The door's diagonal ribs cross over the blower.
    for bar in ([(-51, 46), (-46, 49), (-23, 4), (-27, 0)], [(-30, 48), (-25, 48), (-25, -2), (-30, -2)],
                [(-52, 45), (-23, 45), (-23, 50), (-52, 50)]):
        _face(d, bar, 1.0, "#313237")
    for x, z in ((-47, -2), (-26, 47)):
        _screw(d, x, z, 0.6, r=2.4)
    _solid(d, [(-53, -8), (-21.5, -8), (-10, -12), (-13, -17), (-36, -21), (-53, -12)], 4, 22, "#303136",
           bevel=1.0 * MM)


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], -16 * MM, r_top=4.0 * MM, r_tip=1.2 * MM, z_tip=TIP[2])
    d.tube(0.0, TIP[1], -19 * MM, -16 * MM, 4.2 * MM, BRASS, sides=6)
    _solid(d, [(-10, -16), (10, -16), (10, -5), (-10, -5)], 2, 14, BLOCK, bevel=1.0 * MM)
    d.tube(0.0, 8 * MM, -5 * MM, 0.0, 2.8 * MM, BRASS)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _body(d)
    _top_cover(d)
    _idler(d)
    _gearbox(d)
    _hotend(d)
    _hotend_fan(d)
    _blower(d)


HEAD = HeadDef("prusa_mk4", "PRUSA_MK4", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z), size=0.82)
