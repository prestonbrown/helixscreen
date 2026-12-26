# SPDX-License-Identifier: GPL-3.0-or-later
"""Sovol SV07 and SV07 Plus: a wide blue faceted cover narrowing to its lower edge, with a proud name plate at the foot,
an outlined panel across the top and a round thumbwheel with a triangular web between them.

Measured in millimeters, x from the wheel's center and z from the cover's lower edge, off the front photos in Clever
Creations' SV07 review (https://clevercreations.org/sovol-sv07-3d-printer-review-specs/) and 3DWithUs' SV07 Plus review
(https://3dwithus.com/sovol-sv07-plus-review-3d-printer-testing-settings-tips), and the replacement part photo at
https://www.partsbuilt.com/sv07. The maker's name on the plate is left off.
"""
import math

from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle

COVER, SEAM, WELL, BLACK = "#3f9fc1", "#23687f", "#12303b", "#2c2d32"
LABEL, PROBE_TIP = "#f4d21a", "#1f6fd6"
MM = 1 / 74
TIP = (0.0, 10 * MM, -9 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = 2 * MM, 44 * MM, 70 * MM + COLLET_HEIGHT
WHEEL_Z, WHEEL_R = 42, 17
FACE, BACK = 8, 62  # depths of the upper face and the cover's back
FLAT = dict(amb=1.0, dif=0.0, spec=0.0)


def _facet(d, points, color, **kw):
    d.facet([(x * MM, y * MM, z * MM) for x, y, z in points], color, **kw)


def _behind(d):
    """The carriage plate, the ribbon latches and the probe's barrel."""
    d.solid([(x * MM, z * MM) for x, z in ((-40, 12), (44, 12), (44, 66), (-40, 66))], BACK * MM, (BACK + 4) * MM, BLACK)
    d.tube(33 * MM, 44 * MM, -7 * MM, -3 * MM, 5 * MM, PROBE_TIP)
    d.tube(33 * MM, 44 * MM, -3 * MM, 14 * MM, 6 * MM, BLACK)


def _cover(d):
    outline = [(-32, 0), (32, 0), (42, 23), (43, 64), (38, 70), (-38, 70), (-43, 64), (-42, 23)]
    d.solid([(x * MM, z * MM) for x, z in outline], FACE * MM, BACK * MM, COVER, bevel=5 * MM, amb=0.6, dif=0.52, spec=0.04)
    if d.detail:
        d.facet([(43.1 * MM, y * MM, z * MM) for y, z in circle(50, 55, 3.4, 16)], WELL, **FLAT)
        d.scene.line([(42.7 * MM, 14 * MM, 44 * MM), (42.7 * MM, BACK * MM, 44 * MM)], SEAM, 0.8 * MM)


def _top(d):
    """The heat warning, the opening for the release lever, and the latches behind."""
    _facet(d, [(-15, 20, 70.1), (6, 20, 70.1), (6, 34, 70.1), (-15, 34, 70.1)], LABEL, **FLAT)
    if d.detail:
        _facet(d, [(-3, 22, 70.2), (4, 22, 70.2), (0.5, 31, 70.2)], BLACK, **FLAT)
    for x in (-16, 10):
        d.solid([(x * MM, 70 * MM), ((x + 6) * MM, 70 * MM), ((x + 6) * MM, 80 * MM), (x * MM, 80 * MM)], 56 * MM, 62 * MM, BLACK)
    d.solid([(-10 * MM, 70 * MM), (10 * MM, 70 * MM), (10 * MM, 75 * MM), (-10 * MM, 75 * MM)], 56 * MM, 62 * MM, BLACK)
    _facet(d, [(12, 36, 70.1), (24, 36, 70.1), (24, 54, 70.1), (12, 54, 70.1)], WELL, **FLAT)
    d.solid([(14 * MM, 70 * MM), (19 * MM, 70 * MM), (19 * MM, 79 * MM), (14 * MM, 79 * MM)], 40 * MM, 46 * MM, BLACK)
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT, color=BLACK)


def _panel(d):
    """The outlined panel across the top of the face, its lower corners cut."""
    rim = [(-35, 50), (-31, 46), (31, 46), (35, 50), (35, 62), (13, 62), (10, 59), (-10, 59), (-13, 62), (-35, 62)]
    d.scene.line([(x * MM, FACE * MM - 0.002, z * MM) for x, z in rim + rim[:1]], SEAM, 1.3 * MM)


def _plate(d):
    """The name plate standing proud at the foot, with the ledge above it and a facet on each side."""
    _facet(d, [(-36, FACE, 33), (36, FACE, 33), (27, 0, 21), (-27, 0, 21)], COVER, amb=0.6, dif=0.48, spec=0.0)
    for s in (-1, 1):
        _facet(d, [(s * 36, FACE, 33), (s * 27, 0, 21), (s * 22, 1, 1), (s * 31, FACE + 3, 1), (s * 38.5, FACE + 2, 22)], COVER)
    _facet(d, [(-27, 0, 21), (27, 0, 21), (22, 1, 1), (-22, 1, 1)], COVER)
    edge = [(-24.5, 18.5), (24.5, 18.5), (20.5, 3.5), (-20.5, 3.5)]
    if d.detail:
        d.scene.line([(x * MM, -0.001, z * MM) for x, z in edge + edge[:1]], SEAM, 0.7 * MM)


def _wheel(d):
    """The thumbwheel: a triangle in its middle, each side carried on out to the rim."""
    y = -5 * MM
    d.knob(0, WHEEL_Z * MM, WHEEL_R * MM, y, 3 * MM, COVER, WELL)
    reach, off = 12.4, 5.0
    for i in range(3):
        a = math.pi / 2 + 2 * math.pi * i / 3
        n, t = (math.cos(a), math.sin(a)), (-math.sin(a), math.cos(a))
        ends = [(off * n[0] + s * reach * t[0], WHEEL_Z + off * n[1] + s * reach * t[1]) for s in (-1, 1)]
        d.scene.line([(x * MM, y - 0.003, z * MM) for x, z in ends], COVER, 2.4 * MM)
    d.disc(0, WHEEL_Z * MM, 5 * MM, y - 0.004, COVER, sides=20)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _behind(d)
    d.nozzle(TIP[0], TIP[1], 2 * MM, r_top=6 * MM, r_tip=1.6 * MM, z_tip=TIP[2])
    _cover(d)
    _top(d)
    _panel(d)
    _plate(d)
    _wheel(d)


HEAD = HeadDef("sovol_sv07", "SOVOL_SV07", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z))
