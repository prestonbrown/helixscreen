# SPDX-License-Identifier: GPL-3.0-or-later
"""Sovol SV06 and SV06 Plus: an open black planetary extruder with a big turquoise thumbwheel on its face, the part
blower lying flat below it, the bed probe with its blue tip on the right and the hotend fan on the left.

Measured in millimeters, x from the extruder's center and z from the blower's lower edge, off the front photos in Clever
Creations' SV06 and SV06 Plus reviews (https://clevercreations.org/sovol-sv06-3d-printer-review-specs/ and
https://clevercreations.org/sovol-sv06-plus-3d-printer-review/), taking the motor face as 42 mm. The lettering etched on
the extruder is left off.
"""
import math

from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle

BODY, PLATE, BLOWER, SIDE = "#36373d", "#2a2b30", "#414249", "#4a4b53"
WHEEL, PROBE_TIP, LABEL, SCREW, BRASS, PLUG = "#1ba9c8", "#2196e0", "#f4d21a", "#c3c6cc", "#c9a24b", "#d9dbdd"
MM = 1 / 74
TIP = (2 * MM, 6 * MM, -9 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = 2 * MM, 28 * MM, 62 * MM + COLLET_HEIGHT
WHEEL_Z, WHEEL_R, WHEEL_FRONT = 37, 17.6, -8
FLAT = dict(amb=1.0, dif=0.0, spec=0.0)


def _solid(d, points, y0, y1, color, **kw):
    d.solid([(x * MM, z * MM) for x, z in points], y0 * MM, y1 * MM, color, **kw)


def _box(x0, z0, x1, z1, c=0.0):
    """A rectangle, its corners cut by c."""
    if not c:
        return [(x0, z0), (x1, z0), (x1, z1), (x0, z1)]
    return [(x0 + c, z0), (x1 - c, z0), (x1, z0 + c), (x1, z1 - c), (x1 - c, z1), (x0 + c, z1), (x0, z1 - c), (x0, z0 + c)]


def _back(d):
    """The carriage plate and the ribbon cable's latches on it."""
    _solid(d, _box(-31, 14, 31, 66, 3), 46, 50, PLATE)
    _solid(d, _box(-14, 66, 14, 70), 44, 50, SIDE)
    for x in (-19, 14):
        _solid(d, _box(x, 64, x + 5, 75), 44, 50, PLATE)


def _hotend_fan(d):
    _solid(d, _box(-35, 24, -21, 66, 2), 6, 44, SIDE, bevel=1 * MM)
    if d.detail:
        _solid(d, _box(-28, 34, -21, 50), 3, 6, PLUG)


def _probe(d):
    """The bed probe: its block on the right over the sensor's barrel and blue tip."""
    x, y = 30 * MM, 18 * MM
    d.tube(x, y, 3 * MM, 7 * MM, 4.6 * MM, PROBE_TIP)
    d.tube(x, y, 7 * MM, 30 * MM, 5.6 * MM, BODY)
    _solid(d, _box(24, 26, 40, 66, 3), 8, 26, SIDE, bevel=1 * MM)
    d.tube(32 * MM, 14 * MM, 66 * MM, 68.5 * MM, 2.4 * MM, SCREW)


def _extruder(d):
    """The motor and gearbox, with the heat warning on its top edge."""
    _solid(d, _box(-21, 20, 21, 62, 3.5), 0, 44, BODY, bevel=1.2 * MM)
    label = [(-15, 3), (13, 3), (13, 15), (-15, 15)]
    d.facet([(x * MM, y * MM, 62.1 * MM) for x, y in label], LABEL, **FLAT)
    if d.detail:
        d.facet([(x * MM, y * MM, 62.2 * MM) for x, y in ((3, 5), (11, 5), (7, 13))], "#2a2a22", **FLAT)
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT, color=BRASS)
    for x in (-16, 16):
        for z in (25, 57):
            d.disc(x * MM, z * MM, 2.6 * MM, -0.002, SCREW, sides=12)


def _wheel(d):
    d.disc(0, WHEEL_Z * MM, 5 * MM, -0.003, SCREW, sides=16)
    d.knob(0, WHEEL_Z * MM, WHEEL_R * MM, WHEEL_FRONT * MM, -2 * MM, WHEEL, BODY, rim=0.84)
    for i in range(4):
        a = math.pi / 2 * i
        spoke = []
        for r, w in ((4, 1.5), (9, 1.5), (15, 3.6), (15, -3.6), (9, -1.5), (4, -1.5)):
            spoke.append((r * math.cos(a) - w * math.sin(a), WHEEL_Z + r * math.sin(a) + w * math.cos(a)))
        d.face([(x * MM, z * MM) for x, z in spoke], WHEEL_FRONT * MM - 0.002, WHEEL)
    d.disc(0, WHEEL_Z * MM, 5.4 * MM, WHEEL_FRONT * MM - 0.003, WHEEL, sides=24)
    if d.detail:
        d.disc(0, WHEEL_Z * MM, 3.6 * MM, WHEEL_FRONT * MM - 0.004, "#168fae", sides=20)


def _blower(d):
    """The part blower lying under the extruder, seen on its edge, with its lid screws."""
    _solid(d, _box(-19.5, 2, 19.5, 11, 1.5), -4, 32, BLOWER, bevel=0.8 * MM)
    _solid(d, _box(-19.5, 11.8, 19.5, 15), -4, 32, BLOWER)
    for x in (-16.5, 16.5):
        d.tube(x * MM, -1 * MM, 15 * MM, 16.5 * MM, 1.9 * MM, BRASS, sides=10)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _back(d)
    _hotend_fan(d)
    _probe(d)
    d.nozzle(TIP[0], TIP[1], 3 * MM, r_top=5 * MM, r_tip=1.4 * MM, z_tip=TIP[2])
    _blower(d)
    _solid(d, _box(-17, 15, 17, 21), 2, 40, PLATE)
    _extruder(d)
    _wheel(d)


HEAD = HeadDef("sovol_sv06", "SOVOL_SV06", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z))
