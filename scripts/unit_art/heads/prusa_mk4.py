# SPDX-License-Identifier: GPL-3.0-or-later
"""Prusa MK4: the stock Nextruder. One column at the front, the square gearbox cover over an axial hotend fan in the
same plane, with a brass plate sandwiched behind the cover. The part-cooling blower stands on the left side facing
left, so from the front it is a slim slab, over a duct that reaches in under the hotend. The idler and its two
springs sit on top; a bare aluminum heater block with a brass nozzle shows below the fan.

Measured in millimetres off Prusa's assembly guide photos
(https://help.prusa3d.com/guide/5-nextruder-assembly_434014 and
https://help.prusa3d.com/guide/how-to-install-the-nextruder-v6-nozzle-adapter-mk4-mk3-9_416174), x from the hotend
fan's center and z from its lower edge. The badge printed on the gearbox cover is left off.
"""
from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle, rounded

COVER, FAN, SLAB, DUCT, BACK = "#45464d", "#393a40", "#4d4e55", "#43444a", "#2e2f34"
BRASS, STEEL, BLOCK, NOZZLE_BRASS = "#d0a94e", "#a9acb2", "#c3c6cc", "#c9a24b"
MM = 1 / 90
TIP = (0.0, 6 * MM, -27 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = -1 * MM, 9 * MM, 93 * MM + COLLET_HEIGHT


def _solid(d, points, y0, y1, color, **kw):
    d.solid([(x * MM, z * MM) for x, z in points], y0 * MM, y1 * MM, color, **kw)


def _screw(d, x, z, y, r=2.6):
    d.disc(x * MM, z * MM, r * MM, y * MM, STEEL, sides=12)
    if d.detail:
        d.disc(x * MM, z * MM, r * 0.45 * MM, y * MM - 0.002, "#3a3b40", sides=6)


def _square(x0, z0, x1, z1, c):
    """A rectangle with its corners cut."""
    return [(x0 + c, z0), (x1 - c, z0), (x1, z0 + c), (x1, z1 - c), (x1 - c, z1), (x0 + c, z1), (x0, z1 - c),
            (x0, z0 + c)]


def _idler(d):
    """The idler on top of the gearbox: its lever, the filament fitting and the two springs."""
    _solid(d, rounded([(-18, 81), (-7, 81), (-7, 90), (-18, 87)], 2), 2, 10, COVER)
    _screw(d, -12.5, 85, 1.6, r=2.2)
    _solid(d, [(-6, 81), (4, 81), (4, ENTRY_Z / MM - COLLET_HEIGHT / MM), (-6, ENTRY_Z / MM - COLLET_HEIGHT / MM)],
           4, 14, FAN)
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT, color=FAN)
    for y0 in (11, 3):
        for x in (5.0, 8.0, 11.0, 14.0):
            _solid(d, [(x, 82), (x + 2.0, 82), (x + 2.0, 88), (x, 88)], y0, y0 + 5, "#8d9097")
        _solid(d, [(16.5, 82), (19, 82), (19, 88), (16.5, 88)], y0, y0 + 5, STEEL)


def _back(d):
    """The motor and carriage, kept inside the column's outline."""
    _solid(d, [(-18, 6), (19, 6), (19, 79), (-18, 79)], 14, 36, BACK)


def _gearbox(d):
    """The brass plate, then the cover in front of it."""
    _solid(d, _square(-20.8, 40, 21, 82, 5), 9, 14, BRASS)
    _solid(d, _square(-20, 40, 20, 81, 5), 0, 9, COVER, bevel=0.8 * MM)
    for x, z in ((-14.5, 75), (14.5, 75), (-14.5, 46), (14.5, 46)):
        _screw(d, x, z, -0.3)


def _hotend_fan(d):
    _solid(d, rounded([(-20, 0), (20, 0), (20, 40), (-20, 40)], 2), 0, 14, FAN, bevel=0.8 * MM)
    d.fan(0.0, 20 * MM, 18 * MM, -0.002, ring="#111215", blade="#4a4b52", hub="#303136")
    for x, z in ((-16, 36), (16, 36), (16, 4), (-16, 4)):
        _screw(d, x, z, -0.4, r=2.2)


def _blower(d):
    """The blower seen on edge, with its case seam and screws."""
    _solid(d, rounded([(-33, -4), (-20, -4), (-20, 46), (-33, 46)], 2), 0, 34, SLAB, bevel=1.0 * MM)
    d.face([(-25.6 * MM, 0), (-24.4 * MM, 0), (-24.4 * MM, 43 * MM), (-25.6 * MM, 43 * MM)], -0.002, "#2a2b30")
    for z in (2, 41):
        _screw(d, -29.5, z, -0.4, r=2.0)


def _duct(d):
    """The part-cooling duct, from the blower's foot in under the hotend."""
    _solid(d, [(-33, -4), (-20, -4), (-8, -13), (-10, -17), (-22, -17), (-33, -11)], 2, 20, DUCT, bevel=1.0 * MM)


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], -19 * MM, r_top=6.0 * MM, r_tip=1.5 * MM, z_tip=TIP[2])
    d.tube(0.0, TIP[1], -19 * MM, -15 * MM, 4.6 * MM, NOZZLE_BRASS, sides=6)
    _solid(d, [(-8, -15), (8, -15), (8, -4), (-8, -4)], 3, 14, BLOCK, bevel=1.0 * MM)
    d.tube(0.0, 8 * MM, -4 * MM, 0.0, 2.8 * MM, NOZZLE_BRASS)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _back(d)
    _blower(d)
    _gearbox(d)
    _idler(d)
    _hotend(d)
    _hotend_fan(d)
    _duct(d)


HEAD = HeadDef("prusa_mk4", "PRUSA_MK4", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z), size=0.95)
