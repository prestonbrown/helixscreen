# SPDX-License-Identifier: GPL-3.0-or-later
"""Creality CR-10, the original: a matte black sheet-metal box round a bowden hotend, the hotend fan behind a ring
guard on its face, a part-cooling blower on its right side over a narrow duct, and a warning triangle on the face.

Measured off Creality's published model of the machine
(https://github.com/Creality3DPrinting/CR-10/blob/master/3D/CR-10.STEP), in millimetres over the box's 46 mm
height. The nozzle and the tube fitting stand right of the face's middle, the fitting 31.5 mm back.
"""
import math

from ..head import Drawing, HeadDef, circle

COVER, BLOWER, DUCT = "#35363a", "#2b2c30", "#404147"
SCREW, FITTING, WARNING = "#a9acb2", "#b9bcc2", "#e7c81f"
MM = 1 / 46
# The box, from the nozzle's column and the front plane back.
LEFT, RIGHT, DEPTH = -31.5 * MM, 16.5 * MM, 45 * MM
SIDE = 27.5 * MM
NOZZLE_Y = 31.5 * MM
# The tip keeps its real drop, drawn near the front so the box does not hide it.
TIP = (0.0, 0.06, -7 * MM)
FITTING_TOP = 1.0 + 8.8 * MM
FAN_X, FAN_Z = -7.5 * MM, 0.5


def _on_side(d, outline, x, color, **kw):
    """A flat shape on the plane at x, its points (depth, height)."""
    d.facet([(x, y, z) for y, z in outline], color, **kw)


def _fitting(d):
    d.tube(0.0, NOZZLE_Y, 1.0, 1.0 + 3.8 * MM, 5.0 * MM, FITTING, sides=6)
    d.tube(0.0, NOZZLE_Y, 1.0 + 3.8 * MM, 1.0 + 7.4 * MM, 4.2 * MM, FITTING)
    d.tube(0.0, NOZZLE_Y, 1.0 + 7.4 * MM, FITTING_TOP, 5.2 * MM, FITTING)


def _fan(d):
    flat = dict(amb=0.9, dif=0.2, spec=0.0)
    d.fan(FAN_X, FAN_Z, 18 * MM, -0.002, ring="#111214", blade="#2a2b2f", hub=BLOWER)
    # The guard is part of the cover: a ring on four spokes.
    outer, inner = 12.2 * MM, 8.0 * MM
    sides = 32
    a, b = circle(FAN_X, FAN_Z, outer, sides), circle(FAN_X, FAN_Z, inner, sides)
    for i in range(sides):
        j = (i + 1) % sides
        d.face([a[i], a[j], b[j], b[i]], -0.008, COVER, **flat)
    half = 1.1 * MM
    for dx, dz in ((1, 0), (0, 1), (-1, 0), (0, -1)):
        start, end = inner, 18.3 * MM
        d.face([(FAN_X + dx * r - dz * s, FAN_Z + dz * r + dx * s) for r, s in ((start, -half), (end, -half), (end, half), (start, half))],
               -0.008, COVER, **flat)


def _warning(d):
    x, z, w = 8.0 * MM, 5.5 * MM, 9 * MM
    d.face([(x - w / 2, z), (x + w / 2, z), (x, z + w * 0.87)], -0.004, WARNING, amb=0.95, dif=0.1, spec=0.0)
    if d.detail:
        d.face([(x - 0.007, z + 0.06), (x + 0.007, z + 0.06), (x + 0.007, z + 0.125), (x - 0.007, z + 0.125)], -0.006, COVER)


def _blower(d):
    d.solid([(RIGHT, 3.6 * MM), (SIDE, 3.6 * MM), (SIDE, 43.6 * MM), (RIGHT, 43.6 * MM)], 3 * MM, 43 * MM, BLOWER)
    face = SIDE + 0.002
    cy, cz = 28 * MM, 22 * MM
    _on_side(d, circle(cy, cz, 14 * MM), face, "#121316", amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for i in range(24):
            t = 2 * math.pi * i / 24
            d.scene.line([(face + 0.001, cy + 14 * MM * k * math.cos(t + 0.5 * (k - 0.7)), cz + 14 * MM * k * math.sin(t + 0.5 * (k - 0.7)))
                          for k in (0.66, 0.8, 0.95)], "#47484e", 0.01)
    _on_side(d, circle(cy, cz, 8.5 * MM), face + 0.003, "#33343a", amb=0.8, dif=0.45)
    for y, z in ((5.5, 40.5), (42, 40.5), (5.5, 4), (42, 4)):
        _on_side(d, circle(y * MM, z * MM, 2.0 * MM, 12), face + 0.004, SCREW)


def _duct(d):
    outline = [(14.8 * MM, -1.8 * MM), (20 * MM, -1.8 * MM), (23.5 * MM, -0.4 * MM), (24.8 * MM, 3.4 * MM),
               (14.8 * MM, 3.4 * MM)]
    d.solid(outline, 2.6 * MM, 45 * MM, DUCT)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], -0.04, r_top=4.0 * MM, r_tip=1.0 * MM, block="#a8842f", z_tip=TIP[2])
    d.solid([(LEFT, 0.0), (RIGHT, 0.0), (RIGHT, 1.0), (LEFT, 1.0)], 0.0, DEPTH, COVER, bevel=0.012)
    _fitting(d)
    _fan(d)
    _warning(d)
    _duct(d)
    _blower(d)


HEAD = HeadDef("creality_cr10", "CREALITY_CR10", draw_art, TIP, entry=(0.0, NOZZLE_Y, FITTING_TOP), size=0.66)
