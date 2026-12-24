# SPDX-License-Identifier: GPL-3.0-or-later
"""RatRig V-Core 4's stock head: a black cowl round a 4010 fan, its face edged in an accent line with three spokes
and four upright bars for a guard, a green belt latch on the side, an Orbiter extruder on an aluminum top plate, the
ribbed cable spine standing over it, a wide-bodied hotend below and black ducts sweeping in under it.

Measured in millimetres off the renders in RatRig's own build guide
(https://wiki.ratrig.com/build-guides/v-core-40-toolhead-corexy-or-hybrid), x from the fan's centre and z from the
cowl's lowest point.
"""
from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle, mirror, rounded

ACCENT, BLACK, FACE, DUCT = "#70d912", "#2b2c30", "#38393e", "#303136"
PLATE, SCREW = "#85878d", "#a9acb2"
MM = 1 / 57
FAN_Z = 24.0
TIP = (0.0, 8 * MM, -21 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = -5 * MM, 22 * MM, 83 * MM


def _mm(points):
    return [(x * MM, z * MM) for x, z in points]


def _solid(d, points, y0, y1, color, **kw):
    d.solid(_mm(points), y0 * MM, y1 * MM, color, **kw)


def _face(d, points, y, color, **kw):
    d.face(_mm(points), y * MM, color, **kw)


def _screw(d, x, z, y, r=2.6):
    d.disc(x * MM, z * MM, r * MM, y * MM, SCREW, sides=12)
    if d.detail:
        d.disc(x * MM, z * MM, r * 0.45 * MM, y * MM - 0.002, "#3a3b40", sides=6)


def _spine(d):
    """The cable spine: a ribbed post over the back of the carriage."""
    _solid(d, [(-2, 52), (20, 52), (20, 78), (15, 86), (3, 86), (-2, 78)], 34, 44, BLACK)
    _solid(d, [(4, 82), (16, 82), (16, 112), (4, 112)], 34, 44, BLACK)
    for z in range(88, 114, 7):
        _solid(d, [(2, z), (18, z), (18, z + 4), (2, z + 4)], 32, 45, "#35363b")


def _carriage(d):
    _solid(d, [(-19, 8), (19, 8), (19, 46), (-19, 46)], 9, 40, BLACK)
    _solid(d, [(-21, 46), (23, 46), (23, 50), (-21, 50)], 6, 48, PLATE)


def _extruder(d):
    """The Orbiter: its round motor, the gear housing in front, the filament fitting and the tension wheel."""
    _solid(d, circle(0, 66, 16, 28), 24, 36, BLACK)
    _solid(d, rounded([(-13, 50), (7, 50), (8, 68), (3, 80), (-11, 80), (-14, 68)], 5), 12, 26, BLACK, bevel=1.2 * MM)
    _face(d, circle(-4, 62, 6.5, 24), 11.6, "#55575e")
    _face(d, circle(-4, 62, 4.2, 24), 11.4, "#77797f")
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT, color="#c8682a")
    _solid(d, [(7, 63), (13, 63), (13, 69), (7, 69)], 15, 20, "#c3c6cc")
    _solid(d, circle(16, 66, 6.5, 16), 12, 18, "#222327")


def _duct(d, side):
    """One duct: a flat black sweep from the cowl's back down and in toward the nozzle."""
    outline = [(14, 12), (24, 9), (30, 0), (27, -10), (16, -19), (11, -13), (19, -6), (20, 0), (14, 2)]
    _solid(d, rounded([(side * x, z) for x, z in outline], 4), 14, 28, DUCT, bevel=1.0 * MM)


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], -13 * MM, r_top=4.5 * MM, r_tip=1.2 * MM, block="#a8842f", z_tip=TIP[2])
    _solid(d, rounded([(-7, -15), (7, -15), (12, -2), (13, 10), (-13, 10), (-12, -2)], 4), 2, 18, "#1c1d20", bevel=2.0 * MM)
    if d.detail:
        for x in (-6, -2, 2, 6):
            d.scene.line([(x * MM, 2 * MM - 0.001, -13 * MM), (x * 1.35 * MM, 2 * MM - 0.001, 2 * MM)], "#2f3035", 0.008)


def _cowl(d):
    outline = mirror([(0, 0), (12, 0), (22, 6), (22, 43), (19, 47), (0, 46)])
    _solid(d, outline, 0, 14, BLACK, bevel=1.0 * MM)
    with d.scene.painted("main"):
        _face(d, mirror([(0, 2), (11.5, 2), (20.5, 7), (20.5, 42.5), (18, 45.5), (0, 44.5)]), -0.2, ACCENT, amb=0.9, dif=0.2,
              spec=0.0)
    edge = 1.2
    _face(d, mirror([(0, 2 + edge), (11.2, 2 + edge), (20.5 - edge, 7.6), (20.5 - edge, 42), (17.4, 45.5 - edge), (0, 44.5 - edge)]),
          -0.4, FACE, amb=0.9, dif=0.2, spec=0.0)
    d.fan(0.0, FAN_Z * MM, 19 * MM, -0.012, ring="#111214", blade="#2c2d31", hub="#1f2022")
    for dx, dz in ((-0.866, 0.5), (0.866, 0.5), (0.0, -1.0)):
        half = 2.4
        _face(d, [(dx * r - dz * s, FAN_Z + dz * r + dx * s) for r, s in ((10, -half), (20, -half), (20, half), (10, half))],
              -1.0, FACE)
    _face(d, circle(0, FAN_Z, 12, 28), -1.1, FACE)
    with d.scene.painted("main"):
        for x, half in ((-6.0, 3.5), (-2.0, 7.5), (2.0, 8.5), (6.0, 3.5)):
            _face(d, [(x - 1.2, FAN_Z - half), (x + 1.2, FAN_Z - half), (x + 1.2, FAN_Z + half), (x - 1.2, FAN_Z + half)],
                  -1.3, ACCENT, amb=0.9, dif=0.2, spec=0.0)
    for x in (-16, 16):
        for z in (FAN_Z - 16, FAN_Z + 16):
            _screw(d, x, z, -1.4)


def _latch(d):
    with d.scene.painted("main"):
        _solid(d, rounded([(17, 19), (28, 20), (28, 29), (17, 31)], 2), 16, 22, ACCENT)
    _screw(d, 24, 24.5, 15.8, r=2.8)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _spine(d)
    _duct(d, -1)
    _carriage(d)
    _extruder(d)
    _hotend(d)
    _duct(d, 1)
    _latch(d)
    _cowl(d)


HEAD = HeadDef("ratrig_vcore4", "RATRIG_VCORE4", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z), size=0.61)
