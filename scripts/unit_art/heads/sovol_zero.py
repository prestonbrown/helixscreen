# SPDX-License-Identifier: GPL-3.0-or-later
"""Sovol Zero and SV08 Max: a faceted pale blue shell, its flat front narrowing to a stepped ledge under a top band that slopes back, a large exposed blower low on the face, a round vent in its flank, and a black rear slotted for the rail."""
from ..head import Drawing, HeadDef
from .sovol_sv08 import flank_vent

BLUE, DARK, REAR = "#86afdc", "#101113", "#1c1d20"
EDGE_DEPTH, LEDGE_DEPTH, DEPTH, BACK = 0.1, 0.03, 0.5, 0.66
RAIL_BOTTOM, RAIL_TOP = 0.4, 0.68
SIDE_X = 0.279
TIP = (0.0, 0.12, 0.02)
FAN_Z, FAN_R = 0.45, 0.154
# Right half, bottom centre to top centre: a point on the front (x, depth, z) and the silhouette point it slopes back to.
PLATE_TO_EDGE = [
    ((0.0, 0.0, 0.075), (0.0, 0.05)),
    ((0.121, 0.0, 0.075), (0.144, 0.05)),
    ((0.166, 0.0, 0.3), (SIDE_X, 0.18)),
    ((0.166, 0.0, 0.3), (SIDE_X, 0.3)),
    ((0.076, 0.0, 0.697), (SIDE_X, 0.855)),
    ((0.121, LEDGE_DEPTH, 0.772), (0.241, 0.945)),
    ((0.121, LEDGE_DEPTH, 0.772), (0.196, 1.0)),
    ((0.0, LEDGE_DEPTH, 0.772), (0.0, 1.0)),
]


def _mirrored():
    right = PLATE_TO_EDGE
    return right + [((-p[0], p[1], p[2]), (-e[0], e[1])) for p, e in reversed(right) if p[0] != 0]


def _shell(d):
    ring = _mirrored()
    d.solid([e for _, e in ring], EDGE_DEPTH, DEPTH, BLUE)
    for (p0, e0), (p1, e1) in zip(ring, ring[1:] + ring[:1]):
        d.facet([(e1[0], EDGE_DEPTH, e1[1]), (e0[0], EDGE_DEPTH, e0[1]), p0, p1], BLUE)
    flat = [(p[0], p[2]) for p, _ in ring if p[1] == 0.0]
    d.face(flat, 0.0, BLUE)
    ledge = [p for p, _ in ring if p[1] == LEDGE_DEPTH]
    d.facet([(-0.076, 0.0, 0.697), (0.076, 0.0, 0.697), ledge[0], ledge[-1]], BLUE)


def _rear(d):
    """The black extruder behind the shell, cut through for the rail."""
    w = SIDE_X - 0.03
    d.solid([(-0.18, RAIL_BOTTOM), (0.18, RAIL_BOTTOM), (0.18, RAIL_TOP), (-0.18, RAIL_TOP)], DEPTH - 0.01, BACK - 0.14, "#0d0e10")
    for z0, z1 in ((0.1, RAIL_BOTTOM), (RAIL_TOP, 0.95)):
        d.solid([(-w, z0), (w, z0), (w, z1), (-w, z1)], DEPTH - 0.01, BACK, REAR)


def _clips(d):
    """The pale blue latches on the flank that hold the shell."""
    for z in (0.27, 0.73):
        d.solid([(SIDE_X, z - 0.025), (SIDE_X + 0.02, z - 0.025), (SIDE_X + 0.02, z + 0.025), (SIDE_X, z + 0.025)], DEPTH - 0.07, DEPTH - 0.02, "#7aa6dc")


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _rear(d)
    d.nozzle(TIP[0], TIP[1], 0.08, r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    _shell(d)
    d.blower(0.0, FAN_Z, FAN_R, -0.002)
    if d.detail:
        _clips(d)
    flank_vent(d, SIDE_X + 0.001, 0.26, 0.5, 0.07, BLUE)
    d.collet(0.0, 0.26, 1.0, color="#2f6fd0")


HEAD = HeadDef("sovol_zero", "SOVOL_ZERO", draw_art, TIP, entry=(0.0, 0.26, 1.035))
