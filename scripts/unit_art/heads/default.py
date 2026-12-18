# SPDX-License-Identifier: GPL-3.0-or-later
"""The head drawn for a printer whose own head is not known: an enclosed box, as most stock heads are.

A rounded gray shell with an inset face and the cooling fan in it, over a gray skirt with the hotend
hanging under its middle, and the filament fitting on top. Nothing on it names a maker."""
from ..head import Drawing, HeadDef, mirror, rounded

SHELL, PANEL, DUCT, HOLE = "#a7abb1", "#b6bac0", "#6c7077", "#121316"
HALF_WIDTH = 0.275
DEPTH = 0.5
SKIRT_TOP = 0.22
TOP = 0.96
# The nozzle sits up in the duct's opening just behind its face, the tip just below the duct.
TIP = (0.0, 0.08, -0.015)
FAN_Z, FAN_R = 0.56, 0.18
# The part-cooling duct's front, its right half bottom centre to top centre: it tapers in under
# the shell toward the nozzle and opens round it.
SKIRT = mirror([(0.0, 0.1), (0.065, 0.1), (0.09, 0.035), (0.175, 0.035), (HALF_WIDTH, 0.13), (HALF_WIDTH, SKIRT_TOP), (0.0, SKIRT_TOP)])


def _shell(d):
    body = rounded([(-HALF_WIDTH, SKIRT_TOP), (HALF_WIDTH, SKIRT_TOP), (HALF_WIDTH, TOP), (-HALF_WIDTH, TOP)], 0.07)
    d.solid(body, 0.0, DEPTH, SHELL, bevel=0.035)
    d.face(rounded([(-0.225, SKIRT_TOP + 0.05), (0.225, SKIRT_TOP + 0.05), (0.225, TOP - 0.07), (-0.225, TOP - 0.07)], 0.05), -0.001, PANEL)


def _fan(d):
    """The cooling fan seen from its inlet: a pale rim, a dark throat and a smooth hub."""
    d.disc(0.0, FAN_Z, FAN_R + 0.025, -0.002, "#8e9298")
    d.blower(0.0, FAN_Z, FAN_R, -0.003, throat=HOLE, blade="#3a3b40", hub="#2d2e32", hub_r=0.6)


def _vents(d):
    """Slots down the right flank."""
    x = HALF_WIDTH + 0.001
    for i in range(4):
        z = 0.42 + i * 0.075
        d.facet([(x, 0.14, z), (x, 0.36, z), (x, 0.36, z + 0.03), (x, 0.14, z + 0.03)], "#3a3b3f", amb=0.9, dif=0.3, spec=0.0)


def _hotend(d):
    """In the duct's opening: a dark sock, then the nozzle."""
    d.tube(TIP[0], TIP[1], 0.045, 0.1, 0.055, "#17181b")
    d.nozzle(TIP[0], TIP[1], 0.045, r_top=0.026, r_tip=0.009, block="#a8842f", z_tip=TIP[2])


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _hotend(d)
    d.solid(SKIRT, 0.0, DEPTH, DUCT, bevel=0.012)
    # The outlets either side of the opening, aimed in at the tip.
    for side in (1, -1):
        d.face([(side * 0.095, 0.04), (side * 0.165, 0.04), (side * 0.172, 0.052), (side * 0.1, 0.052)], -0.001, HOLE)
    _shell(d)
    _fan(d)
    if d.detail:
        _vents(d)
    d.collet(0.0, 0.25, TOP)


HEAD = HeadDef("default", "DEFAULT", draw_art, TIP, entry=(0.0, 0.25, TOP + 0.035))
