# SPDX-License-Identifier: GPL-3.0-or-later
"""MedusaHC: a row of printed hot end docks clamped to the printer's front frame extrusion.

Each dock is a grey base round the black extrusion with a purge bin hanging under it. The
parked hot end stands in the dock with its plate towards the print area, so from outside the
printer only its fin rises over the base: a thin perforated plate across the row's depth,
carrying the filament in at its top. Every tool keeps its own filament in its own hot end, so
nothing merges. It holds no spools: the spool look stands them behind the docks.

The hot end is the one heads/medusahc.py draws on the carriage, measured from the MedusaHC V0.2
STEP assembly (fin, filament block, plate). The dock's sizes come from the project's renders
(Irbis3D/MedusaHC, Images/V-Front.png and V-Back.png). A DIY unit: these are the renders' colours.
"""
import math

from .. import feeder, kit
from ..kit import UnitDef

MM = 0.25 / 100.0  # the shared frame: a 200 mm spool has radius 0.25
PITCH = 56.0 * MM
LANE_COUNTS = (2, 3, 4, 5, 6)
DOCK_W = 50.0 * MM
BASE_D = 44.0 * MM
BIN_TOP, BASE_TOP = 100.0 * MM, 148.0 * MM
DOCK, BIN, TOOL = "#a4a5a8", "#97989b", "#b9bec8"
EXTRUSION, DARK, SCREW = "#1d1e20", "#3a3c41", "#e4e5e7"
# The hot end in its own frame (heads/medusahc.py): y back from its plate, z up, the fin starting
# at its plate's top, which stands level with the dock's top.
FIN_X = (-3.2 * MM, 2.3 * MM)
FIN_PROFILE = [(0.0, 66.0), (31.2, 66.0), (31.2, 112.0), (22.2, 112.0), (12.0, 109.0), (0.0, 104.0)]
BLOCK_X, BLOCK_Y, BLOCK_Z = (-6.0 * MM, 5.5 * MM), (22.2, 33.5), (112.0, 125.3)
COLLET_Y = 27.8
# The plate faces the carriage, inside the printer: the fin runs from it out towards the viewer.
PLATE_Y = 42.0 * MM


def _tool_point(y, z):
    """A point of the hot end's (y, z) side, in the unit's frame."""
    return (PLATE_Y - y * MM, BASE_TOP + (z - 66.0) * MM)


def _centers(n):
    return [PITCH * (i + 0.5) for i in range(n)]


def inlet(x):
    """Where lane's filament enters its hot end: the collet on top of the filament block."""
    y, z = _tool_point(COLLET_Y, BLOCK_Z[1])
    return (x, y, z)


def _fin(sc, x, detail):
    """The fin, its side listed for feeder.solid: from the foot nearest the viewer, up, over
    and down the far end."""
    profile = [_tool_point(y, z) for y, z in (FIN_PROFILE[1], FIN_PROFILE[2], FIN_PROFILE[3], FIN_PROFILE[4], FIN_PROFILE[5], FIN_PROFILE[0])]
    feeder.solid(sc, profile, x + FIN_X[0], x + FIN_X[1], TOOL)
    if not detail:
        return
    face = x + FIN_X[1] + 0.0003

    def top(y):
        return 104.0 + 5.0 * y / 12.0 if y < 12.0 else 109.0 + 3.0 * (y - 12.0) / 10.2

    # The hex windows through it, a staggered grid kept clear of its edges.
    for row, z in enumerate((72.5, 79.0, 85.5, 92.0, 98.5)):
        for y in ((4.6, 13.6, 22.6) if row % 2 == 0 else (9.1, 18.1, 27.1)):
            if y + 2.6 < 31.2 and z + 2.6 < top(y):
                sc.poly([(face, *_tool_point(y + 2.4 * math.cos(math.pi * i / 3), z + 2.4 * math.sin(math.pi * i / 3))) for i in range(6)], DARK)


def _block(sc, x, detail):
    (y1, z0), (y0, z1) = _tool_point(BLOCK_Y[0], BLOCK_Z[0]), _tool_point(BLOCK_Y[1], BLOCK_Z[1])
    feeder.box(sc, x + BLOCK_X[0], x + BLOCK_X[1], y0, y1, z0, z1, TOOL)
    cx, cy, cz = inlet(x)
    r = 3.6 * MM if detail else 4.4 * MM
    sc.poly([(cx + r * math.cos(2 * math.pi * i / 12), cy + r * math.sin(2 * math.pi * i / 12), cz + 0.0003) for i in range(12)], "#26272b")


def _plate(sc, x):
    """The hot end's plate behind the fin, its top just showing over the dock."""
    y0, y1 = PLATE_Y, PLATE_Y + 5.2 * MM
    feeder.box(sc, x - 16.5 * MM, x + 16.5 * MM, y0, y1, BASE_TOP - 30.0 * MM, BASE_TOP + 1.0 * MM, TOOL)


def _bin(sc, x):
    """The purge bin under the base, a little narrower at its foot."""
    h0, h1 = DOCK_W / 2 - 1.5 * MM, DOCK_W / 2 - 4.0 * MM
    y0, y1 = 2.0 * MM, 30.0 * MM
    foot = 20.0 * MM
    sc.prism([(x + h0, y0), (x + h0, y1), (x - h0, y1), (x - h0, y0)], foot, BIN_TOP, BIN, amb=0.72, dif=0.5, spec=0.1, power=16)
    sc.prism([(x + h1, y0 + 1.0 * MM), (x + h1, y1 - 1.0 * MM), (x - h1, y1 - 1.0 * MM), (x - h1, y0 + 1.0 * MM)], 0.0, foot, BIN, amb=0.72, dif=0.5, spec=0.1, power=16)


def _base_profile():
    """The dock base's side: a flat front, rounded over the top, square at the back."""
    pts = [(0.0, BIN_TOP), (0.0, BASE_TOP), (BASE_D, BASE_TOP), (BASE_D, BIN_TOP)]
    return kit.fillet(pts, [0, 14.0 * MM, 4.0 * MM, 0], closed=False, steps=6)


def _base(sc, lane, x, detail):
    feeder.solid(sc, _base_profile(), x - DOCK_W / 2, x + DOCK_W / 2, DOCK)
    # The slot the hot end's latch rides in, slanted across the front.
    z = BIN_TOP + 26.0 * MM
    slot = [(x - 6.0 * MM, z), (x + 2.0 * MM, z + 14.0 * MM), (x + 7.0 * MM, z + 12.0 * MM), (x - 1.0 * MM, z - 2.0 * MM)]
    sc.poly([(a, -0.0005, b) for a, b in slot], "#5c5e63")
    if detail:
        for dx in (-17.0, -9.0):
            feeder.disc(sc, x + dx * MM, -0.001, BIN_TOP + 9.0 * MM, 2.6 * MM, SCREW, n=12)
    # The filament leaves for its hot end on the carriage from under the dock.
    kit.outlet(sc, lane, (x, 16.0 * MM, 0.0))


def _body(n):
    centers = _centers(n)
    width = PITCH * n

    def body(sc, detail):
        for x in centers:
            _plate(sc, x)
            _fin(sc, x, detail)
            _block(sc, x, detail)
        # The frame extrusion the docks clamp round, showing between them and past the ends.
        feeder.box(sc, -12.0 * MM, width + 12.0 * MM, 12.0 * MM, 32.0 * MM, BIN_TOP + 14.0 * MM, BIN_TOP + 34.0 * MM, EXTRUSION)
        for x in centers:
            _bin(sc, x)
        for lane, x in enumerate(centers):
            _base(sc, lane, x, detail)

    return body


def _tubes(n):
    centers = _centers(n)

    def tubes(scene, colors, width):
        for lane, (x, col) in enumerate(zip(centers, colors)):
            x0, y0, z0 = inlet(x)
            feeder.tube(scene, feeder.bend((x0, y0, z0), (x0, y0, z0 + 0.12), (x0 - 0.02, y0 + 0.1, z0 + 0.22)), col, lane, width)

    return tubes


def _look(which):
    def draw(scene, colors, tier):
        n = len(colors)
        spools, stubs = feeder.looks(_body(n), PITCH * n / 2, PLATE_Y + 6.0 * MM, _tubes(n))
        (spools if which == "spools" else stubs)(scene, colors, tier)

    return draw


UNIT = UnitDef(
    "medusahc",
    4,
    _look("spools"),
    feeder.tray_strip(0xa4a5a8, 0xb9bec8),
    lane_variants=LANE_COUNTS,
    stub_art=_look("stubs"),
)
UNIT.tray.combiner = "per_tool"
