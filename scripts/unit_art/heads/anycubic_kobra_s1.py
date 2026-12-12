# SPDX-License-Identifier: GPL-3.0-or-later
"""Anycubic Kobra S1: a flat silver cover with rounded edges and a blower set high in it, on an orange foot notched for the nozzle, over a grey extruder cut through for the rail."""
import math

from ..head import Drawing, HeadDef, lofted_cover, wordmark

SILVER, ORANGE, GROOVE, DARK, CARRIAGE = "#c9ccd0", "#e4572e", "#b8401f", "#141518", "#3c3e42"
HALF, FOOT_HALF, DEPTH, BACK = 0.267, 0.255, 0.42, 0.62
BOTTOM, SEAM, TOP = 0.05, 0.3, 1.0
RAIL_BOTTOM, RAIL_TOP = 0.42, 0.7
EDGE_RADIUS = 0.05
TIP = (0.0, 0.1, 0.0)
FAN_Z, FAN_R = 0.659, 0.148


def _cover_lean(z):
    """Flat, rolling back over a soft radius into the top."""
    t = max(0.0, (z - (TOP - EDGE_RADIUS)) / EDGE_RADIUS)
    return EDGE_RADIUS * (1 - math.sqrt(max(0.0, 1 - t * t)))


def _foot_half(z):
    """The foot narrows a little toward its rounded bottom corners."""
    edge = z - BOTTOM
    return FOOT_HALF - 0.035 * max(0.0, 1 - edge / 0.04) ** 2


def _carriage(d):
    d.solid([(-0.17, RAIL_BOTTOM), (0.17, RAIL_BOTTOM), (0.17, RAIL_TOP), (-0.17, RAIL_TOP)], DEPTH - 0.01, BACK - 0.12, "#202124")
    w = HALF - 0.04
    for z0, z1 in ((0.12, RAIL_BOTTOM), (RAIL_TOP, 0.96)):
        d.solid([(-w, z0), (w, z0), (w, z1), (-w, z1)], DEPTH - 0.01, BACK, CARRIAGE)


def _foot(d):
    # Lofted only where the outline changes: a flat run of stations shows its seams.
    lofted_cover(d, lambda z: 0.006, _foot_half, 0.035, BOTTOM, BOTTOM + 0.04, DEPTH, ORANGE, stations=6)
    lofted_cover(d, lambda z: 0.006, _foot_half, 0.035, BOTTOM + 0.04, SEAM + 0.01, DEPTH, ORANGE, stations=1)
    d.face([(-0.06, BOTTOM), (0.06, BOTTOM), (0.06, 0.125), (-0.06, 0.125)], 0.004, DARK, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for x in (-0.17, 0.18):
            d.scene.line([(x, 0.005, 0.07), (x, 0.005, 0.27)], GROOVE, 0.007)


def _side_vents(d):
    """The slanted slots low on the cover's flank."""
    if not d.detail:
        return
    x = HALF + 0.001
    for i in range(5):
        y = 0.1 + i * 0.05
        d.facet([(x, y, 0.34), (x, y + 0.018, 0.34), (x, y + 0.04, 0.46), (x, y + 0.022, 0.46)], DARK, amb=0.9, dif=0.2, spec=0.0)


def _fan(d):
    d.disc(0.0, FAN_Z, FAN_R * 1.1, -0.001, "#dfe1e3", amb=0.75, dif=0.4)
    d.blower(0.0, FAN_Z, FAN_R, -0.002)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _carriage(d)
    d.nozzle(TIP[0], TIP[1], 0.08, r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    _foot(d)
    lofted_cover(d, _cover_lean, lambda z: HALF, EDGE_RADIUS, SEAM, TOP - EDGE_RADIUS, DEPTH, SILVER, stations=1)
    lofted_cover(d, _cover_lean, lambda z: HALF, EDGE_RADIUS, TOP - EDGE_RADIUS, TOP, DEPTH, SILVER, stations=8)
    _fan(d)
    _side_vents(d)
    d.collet(0.0, 0.25, TOP, color="#2a2b2f")
    if d.detail:
        wordmark(d, "ANYCUBIC", 0.0, 0.368, 0.03, 0.031, 0.0136, "#f3f4f5", 0.0065)


HEAD = HeadDef("anycubic_kobra_s1", "ANYCUBIC_KOBRA_S1", draw_art, TIP, entry=(0.0, 0.25, TOP + 0.035))
