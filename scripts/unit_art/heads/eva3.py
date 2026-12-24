# SPDX-License-Identifier: GPL-3.0-or-later
"""RatRig V-Core 3's stock head: the EVA 3 carriage with RatRig's printed front shroud round a 4010 fan, an LGX Lite
extruder and its round pancake motor on top, a wide-bodied hotend below and two black ducts hooking in under it.

Measured in millimetres off the renders in RatRig's own build guide
(https://wiki.ratrig.com/build-guides/v-core-31-eva-30-heat-insert-assembly), x from the fan's centre and z from the
shroud's lowest point. The shroud's two raised horns, three fan spokes and solid centre are its own shape; the
maker's mark on that centre is left off.
"""
from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle, mirror, rounded

SHROUD, BLACK, DUCT = "#70d912", "#2b2c30", "#303136"
SCREW, LEVER = "#a9acb2", "#d9dadd"
MM = 1 / 57
FAN_Z = 24.0
TIP = (0.0, 8 * MM, -23 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = -5 * MM, 22 * MM, 84 * MM


def _mm(points):
    return [(x * MM, z * MM) for x, z in points]


def _solid(d, points, y0, y1, color, **kw):
    d.solid(_mm(points), y0 * MM, y1 * MM, color, **kw)


def _face(d, points, y, color, **kw):
    d.face(_mm(points), y * MM, color, **kw)


def _screw(d, x, z, y, r=2.4):
    d.disc(x * MM, z * MM, r * MM, y * MM, SCREW, sides=12)
    if d.detail:
        d.disc(x * MM, z * MM, r * 0.45 * MM, y * MM - 0.002, "#3a3b40", sides=6)


def _motor(d):
    """The pancake motor behind the extruder, seen past its right side."""
    _solid(d, circle(9, 68, 18, 24), 34, 52, BLACK)
    if d.detail:
        d.disc(9 * MM, 68 * MM, 14 * MM, 34 * MM - 0.001, "#36373c")


def _carriage(d):
    with d.scene.painted("main"):
        _solid(d, [(-20, 6), (20, 6), (20, 44), (-20, 44)], 9, 36, SHROUD)
    _solid(d, [(-21, 43), (21, 43), (21, 49), (-21, 49)], 6, 38, BLACK)


def _extruder(d):
    _solid(d, rounded([(-16, 49), (14, 49), (15, 66), (9, 79), (-13, 79), (-17, 68)], 4), 10, 34, BLACK, bevel=1.2 * MM)
    _face(d, circle(-2, 63, 8, 24), 9.6, "#222327", amb=0.9, dif=0.2, spec=0.0)
    _face(d, circle(-2, 63, 5, 24), 9.4, BLACK)
    for x, z in ((-12, 54), (10, 75)):
        _screw(d, x, z, 9.2)
    # The tension wheel stands out of the right side; the idler lever rises over the top.
    _solid(d, [(13, 57), (19, 57), (19, 70), (13, 70)], 14, 24, "#54565c")
    _solid(d, rounded([(4, 79), (10, 79), (10, 90), (4, 90)], 2.5), 18, 24, LEVER)
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT)


def _duct(d, side):
    """One black duct: out of the carriage, round, and in toward the nozzle."""
    outline = [(14, 7), (27, 6), (33, 0), (33, -6), (27, -12), (15, -18), (12, -13), (22, -7), (24, -3), (21, -1), (14, -1)]
    _solid(d, rounded([(side * x, z) for x, z in outline], 4), 12, 24, DUCT, bevel=1.0 * MM)


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], -14 * MM, r_top=4.5 * MM, r_tip=1.2 * MM, block="#a8842f", z_tip=TIP[2])
    _solid(d, [(-9, -15), (9, -15), (12, 10), (-12, 10)], 2, 18, "#1c1d20", bevel=2.0 * MM)
    if d.detail:
        for x in (-6, -2, 2, 6):
            d.scene.line([(x * MM, 2 * MM - 0.001, -13 * MM), (x * 1.2 * MM, 2 * MM - 0.001, 2 * MM)], "#2f3035", 0.008)


def _shroud(d):
    outline = _mm(mirror([(0, 0), (15, 1), (22, 11), (22, 35), (20, 46), (22, 51), (17, 57), (11, 49), (7, 45), (0, 43)]))
    with d.scene.painted("main"):
        d.solid(outline, 0.0, 9 * MM, SHROUD, bevel=1.5 * MM)
    d.fan(0.0, FAN_Z * MM, 19 * MM, -0.002, ring="#111214", blade="#2c2d31", hub="#1f2022")
    # The guard is the shroud itself: a solid centre on three spokes.
    with d.scene.painted("main"):
        for dx, dz in ((0.0, 1.0), (-0.866, -0.5), (0.866, -0.5)):
            half = 2.6
            _face(d, [(dx * r - dz * s, FAN_Z + dz * r + dx * s) for r, s in ((10, -half), (20, -half), (20, half), (10, half))],
                  -0.5, SHROUD)
        _face(d, circle(0, FAN_Z, 11.5, 28), -0.6, SHROUD)
    for x in (-16, 16):
        for z in (FAN_Z - 16, FAN_Z + 16):
            _screw(d, x, z, -0.8)
    for side in (-1, 1):
        for z in (19, 25):
            _face(d, [(side * 17, z), (side * 20.5, z + 2.5), (side * 20.5, z + 4.5), (side * 17, z + 2)], -0.4, "#1c1d20",
                  amb=0.9, dif=0.2, spec=0.0)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _motor(d)
    _duct(d, -1)
    _carriage(d)
    _extruder(d)
    _hotend(d)
    _duct(d, 1)
    _shroud(d)


HEAD = HeadDef("eva3", "EVA3", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z), size=0.66)
