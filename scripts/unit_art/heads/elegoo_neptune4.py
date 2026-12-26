# SPDX-License-Identifier: GPL-3.0-or-later
"""Elegoo Neptune 4, 4 Pro, 4 Plus and 4 Max: a navy cover with a wide-footed, narrow-topped face, a sunken panel of five
upturned louvers in it, a blower housing with a round inlet on each flank, and the feed gear standing out of the top.

Measured in millimeters, x from the face's center and z from the feet, off the square-on photo in Elegoo's fan guide
(https://wiki.elegoo.com/neptune/neptune-44pro-model-cooling-fan-replacement) and the side view in Tom's Hardware's
Neptune 4 Plus review (https://tomshardware.com/3d-printing/elegoo-neptune-4-plus-3d-printer-review). The badge printed
on the face is left off.
"""
from ..head import COLLET_HEIGHT, Drawing, HeadDef, circle

COVER, HOUSING, SLAT = "#44475a", "#404354", "#4b4e62"
GAP, PANEL, WELL, HUB, GEAR = "#1d1e28", "#393c4e", "#15161b", "#2b2c33", "#232429"
WARNING, SCREW = "#f0d21c", "#b9bcc2"
MM = 1 / 83
TIP = (0.0, 7 * MM, -7 * MM)
ENTRY_X, ENTRY_Y, ENTRY_Z = -3 * MM, 40 * MM, 83 * MM + COLLET_HEIGHT
# The cover's edge where the face turns into the flank: (half width, height).
TOP, HIP, FOOT = (24, 80), (30, 14), (27, 0)
FLANK, BACK = 14, 62  # depths the flank runs between
FLAT = dict(amb=1.0, dif=0.0, spec=0.0)


def _facet(d, points, color, **kw):
    d.facet([(x * MM, y * MM, z * MM) for x, y, z in points], color, **kw)


def _housing(d, side):
    """A blower housing on one flank, its upper front corner cut."""
    inner, outer = side * 27, side * 36
    edge = [(16, 6), (16, 50), (25, 59), (BACK, 59)]
    for (y0, z0), (y1, z1) in zip(edge, edge[1:]):
        _facet(d, [(inner, y0, z0), (outer, y0, z0), (outer, y1, z1), (inner, y1, z1)], HOUSING)
    if side < 0:
        return
    _facet(d, [(outer, y, z) for y, z in edge + [(BACK, 6)]], HOUSING)
    cy, cz = 41, 29
    d.facet([(outer * MM + 0.001, y * MM, z * MM) for y, z in circle(cy, cz, 14)], WELL, **FLAT)
    d.facet([(outer * MM + 0.002, y * MM, z * MM) for y, z in circle(cy + 1, cz - 0.5, 10.5)], HUB, **FLAT)


def _flank(d):
    """The cover's right flank and top, with the vent slots behind the face."""
    (tx, tz), (hx, hz), (fx, fz) = TOP, HIP, FOOT
    _facet(d, [(tx, FLANK, tz), (tx, BACK, tz), (hx, BACK, hz), (hx, FLANK, hz)], COVER)
    _facet(d, [(hx, FLANK, hz), (hx, 30, hz), (fx, 30, fz), (fx, FLANK, fz)], COVER)
    if d.detail:
        for i in range(5):
            y = 18 + i * 3.4
            _facet(d, [(25.3, y, 66), (25.3, y + 1.5, 66), (24.4, y + 1.5, 76), (24.4, y, 76)], GAP, **FLAT)
    _facet(d, [(-21, FLANK, 83), (21, FLANK, 83), (21, BACK, 83), (-21, BACK, 83)], COVER)
    _facet(d, [(21, FLANK, 83), (21, BACK, 83), (tx, BACK, tz), (tx, FLANK, tz)], COVER)


def _on_top(d):
    """The release lever, the feed gear and the heat warning."""
    d.collet(ENTRY_X, ENTRY_Y, ENTRY_Z - COLLET_HEIGHT, color=GEAR)
    d.solid([(-22 * MM, 82 * MM), (-17 * MM, 82 * MM), (-20 * MM, 91 * MM), (-24 * MM, 92 * MM)], 40 * MM, 46 * MM, COVER)
    gear = [(x, z) for x, z in circle(9, 77, 12) if z > 82]
    d.solid([(x * MM, z * MM) for x, z in gear], 29 * MM, 35 * MM, GEAR)
    _facet(d, [(-4, 18, 83.1), (7, 18, 83.1), (1.5, 27, 83.1)], WARNING, **FLAT)


def _face(d):
    """The face: a crease runs from each top corner in to the sunken panel, then out to the foot."""
    (tx, tz), (hx, hz), (fx, fz) = TOP, HIP, FOOT
    _facet(d, [(-21, FLANK, 83), (21, FLANK, 83), (22, 9, tz), (-22, 9, tz)], COVER)
    for s in (-1, 1):
        _facet(d, [(s * 21, FLANK, 83), (s * tx, FLANK, tz), (s * 22, 9, tz)], COVER)
        _facet(d, [(s * 22, 9, tz), (s * 16, 3, 55), (s * 28, 0, hz), (s * hx, FLANK, hz), (s * tx, FLANK, tz)], COVER)
        _facet(d, [(s * 28, 0, hz), (s * 25, 4, fz), (s * fx, FLANK, fz), (s * hx, FLANK, hz)], COVER)
    _facet(d, [(-22, 9, tz), (22, 9, tz), (16, 3, 55), (-16, 3, 55)], COVER)
    _facet(d, [(-28, 0, hz), (28, 0, hz), (25, 4, fz), (13, 4, fz), (12, 3, 4), (-12, 3, 4), (-13, 4, fz), (-25, 4, fz)], COVER)
    _facet(d, [(-16, 3, 55), (16, 3, 55), (28, 0, hz), (-28, 0, hz)], GAP, **FLAT)
    _facet(d, [(-14.5, 3, 53), (14.5, 3, 53), (10.5, 5, 49), (-10.5, 5, 49)], PANEL, amb=0.75, dif=0.2, spec=0.0)
    _facet(d, [(-10.5, 5, 49), (10.5, 5, 49), (14, 4, 36), (-14, 4, 36)], PANEL)
    for s in (-1, 1):
        _facet(d, [(s * 14.5, 3, 53), (s * 10.5, 5, 49), (s * 14, 4, 36), (s * 20.2, 2, 37)], SLAT)


def _louvers(d):
    """Five slats across the panel, each turned up at both ends."""
    for i in range(5):
        z = 32.5 - i * 4.4
        w = 19.5 + i * 1.45
        rise, tail, t = 4.0, 5.5, 2.9
        d.face([(x * MM, h * MM) for x, h in (
            (-w, z + rise), (-w + tail, z), (w - tail, z), (w, z + rise), (w + 0.6, z + rise - t), (w - tail + 0.6, z - t),
            (-w + tail - 0.6, z - t), (-w - 0.6, z + rise - t))], (1.6 - 0.2 * i) * MM, SLAT)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _housing(d, -1)
    _flank(d)
    _housing(d, 1)
    _on_top(d)
    d.nozzle(TIP[0], TIP[1], 2 * MM, r_top=5 * MM, r_tip=1.4 * MM, z_tip=TIP[2])
    _face(d)
    _louvers(d)
    if d.detail:
        d.disc(33 * MM, 51 * MM, 1.8 * MM, 20 * MM, SCREW, sides=12)


HEAD = HeadDef("elegoo_neptune4", "ELEGOO_NEPTUNE4", draw_art, TIP, entry=(ENTRY_X, ENTRY_Y, ENTRY_Z))
