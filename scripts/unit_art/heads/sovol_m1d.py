# SPDX-License-Identifier: GPL-3.0-or-later
"""Sovol M1D: the nozzle carriage with its docked nozzle picked up. A tall silver cover with slanted vent slots over a
round fan grill, the black carriage behind it, the picked-up nozzle's stem and tube standing on the back, and its
heater block under the cover.

Measured in millimeters, x from the cover's center and z from the cover's lower edge, off the photos in Sovol's wiki
(https://wiki.sovol3d.com/en/M1D/M1D-Right-Stepper-Value-Calibration-Camera-Replacement and
https://wiki.sovol3d.com/en/M1D/M1D-Right-Toolhead-Nozzle-Clog-Cleaning), taking the cover as 50 mm wide.
"""
import math

from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle, rounded

COVER, COVER_SIDE, SLOT = "#b4b7bd", "#a2a5ab", "#3b3d42"
BODY, PLATE, SOCK, FINS, SCREW = "#34353a", "#25262a", "#3f4046", "#55575e", "#b9bcc2"
TUBE, COLLET, BRAID = "#dfe3e8", "#2b86d9", "#222327"
MM = 1 / 112
TIP = (0.0, 10 * MM, -23 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = 9 * MM, 40 * MM, 126 * MM + COLLET_HEIGHT
FLAT = dict(amb=1.0, dif=0.0, spec=0.0)


def _solid(d, points, y0, y1, color, bevel=0.0, **kw):
    d.solid([(x * MM, z * MM) for x, z in points], y0 * MM, y1 * MM, color, bevel=bevel * MM, **kw)


def _box(x0, z0, x1, z1):
    return [(x0, z0), (x1, z0), (x1, z1), (x0, z1)]


def _tube(d, x, y, z0, z1, r, color):
    d.tube(x * MM, y * MM, z0 * MM, z1 * MM, r * MM, color)


def _docked_nozzle(d):
    """The picked-up nozzle on the carriage's back: its finned sink, its stem and the filament tube's blue collet."""
    _solid(d, _box(-13, 24, 29, 72), 42, 54, BODY, bevel=1)
    if d.detail:
        for z in range(30, 70, 7):
            _solid(d, _box(29, z, 33, z + 3), 42, 54, FINS)
    _solid(d, _box(2, 72, 16, 110), 34, 46, PLATE, bevel=1)
    _tube(d, 9, 40, 110, 121, 4.2, TUBE)
    _tube(d, 9, 40, 121, 126, 5.4, COLLET)
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT)


def _carriage(d):
    _solid(d, rounded(_box(-27, 12, 27, 98), 3), 13, 40, BODY, bevel=1)
    _solid(d, rounded(_box(-22, 98, 22, 108), 2), 10, 34, PLATE, bevel=1)
    for x in (-18, 16):
        _solid(d, _box(x, 108, x + 3, 114), 14, 22, PLATE)
    # The braided cable's gland and its cable.
    _tube(d, -7, 22, 108, 116, 6, PLATE)
    _tube(d, -7, 22, 116, 132, 4, BRAID)


def _hotend(d):
    _solid(d, _box(-12, 7, 12, 14), 6, 24, PLATE)
    _solid(d, rounded(_box(-9, -12, 9, 9), 2), 4, 20, SOCK, bevel=1)
    d.nozzle(TIP[0], TIP[1], -12 * MM, r_top=5 * MM, r_tip=1.6 * MM, z_tip=TIP[2])


def _cover(d):
    """The front cover, narrowing a little to its foot, with the raised tab on its top edge."""
    _solid(d, rounded([(-22, 9), (22, 9), (25, 17), (25, 96), (-25, 96), (-25, 17)], 3), 0, 13, COVER, bevel=1.5)
    _solid(d, rounded([(-10, 86), (10, 86), (8, 104), (-8, 104)], 2), -3, 10, COVER, bevel=1)


def _slots(d):
    """The slanted vent slots: 45 degree lines clipped to a window on the cover's face."""
    x0, x1, z0, z1 = -18, 18, 42, 80
    step = 7 if d.detail else 12
    for k in range(z0 - x1 + 5, z1 - x0 - 3, step):
        a, b = max(x0, z0 - k), min(x1, z1 - k)
        if b - a > 3:
            d.scene.line([(a * MM, -0.004, (a + k) * MM), (b * MM, -0.004, (b + k) * MM)], SLOT, (1.8 if d.detail else 3.2) * MM)


def _fan(d):
    """The round grill low on the cover: a dark well crossed by a ring and swept spokes."""
    cz = 25
    d.disc(0, cz * MM, 14 * MM, -0.003, SLOT, **FLAT)
    if d.detail:
        d.scene.line([(x, -0.004, z) for x, z in circle(0, cz * MM, 9 * MM, 32) + [(9 * MM, cz * MM)]], COVER_SIDE, 1.3 * MM)
        for i in range(7):
            a = 2 * math.pi * i / 7
            arc = [(r * math.cos(a + r / 18) * MM, -0.005, (cz + r * math.sin(a + r / 18)) * MM) for r in (4, 7, 10, 14)]
            d.scene.line(arc, COVER_SIDE, 1.3 * MM)
    d.disc(0, cz * MM, 4.6 * MM, -0.006, COVER_SIDE, **FLAT)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _docked_nozzle(d)
    _carriage(d)
    _hotend(d)
    _cover(d)
    _slots(d)
    _fan(d)


HEAD = HeadDef("sovol_m1d", "SOVOL_M1D", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z), size=0.95)
