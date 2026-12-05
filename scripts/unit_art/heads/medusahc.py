# SPDX-License-Identifier: GPL-3.0-or-later
"""MedusaHC printhead, measured from the MedusaHC V0.2 STEP assembly and checked against a running machine's photos.

The carriage carries a Dragon Burner cowl with two 4010 blowers, its duct tops rounded over. The hot end tool slots
into its middle from the front: a plate round its 3010 fan, with four magnets, a window over the fan and a thin
perforated fin that carries the filament in at its top. The shared feeder sits on the cowl: a plate with a window
on the left, the spiral-cut lever on the right with its tension spring and knob, an idler arm across the top, the
drive gear behind the lever and a round NEMA14 behind them all. Shapes follow a running machine's photos; colors
follow the project's render. Sizes are in millimeters; z counts up from the duct feet's underside, y back from the
tool's front. Its printed parts take the owner's colors: the navy cowl and ducts main, the light grey tool plate,
fin, filament block, idler arm and foot bar accent, and the darker grey feeder plates, lever and motor plate panels.
"""
import math

from .. import kit
from ..head import Drawing, HeadDef, rounded
from . import dragonburner as db

MM = db.MM
# Colors sampled from the project's render (Irbis3D/MedusaHC Images/V-Front.png, front-lit faces): the tool, fin,
# idler arm and foot bar light grey, the feeder plates and lever a darker grey, the cowl and ducts navy, the blowers
# black, the motor a grey can with a black end, white screw heads and a light grey knob on a steel spring.
TOOL, ARM, FEEDER, LEVER, COWL, MOTOR, MOTOR_END, BLOWER = (
    "#969696", "#8d8d8d", "#5b5a59", "#646362", "#242a63", "#8c8c8c", "#2f2f2f", "#222322")
HOLE, SCREW_HEAD, SCREW_RING = "#121315", "#d6d6d7", "#a9a9aa"
MAGNET, SPRING, KNOB = "#c8cad0", "#a8a39f", "#b3aba7"
FAN_WELL, FAN_BLADE, FAN_HUB, FAN_HUB_RING = "#5e5e5e", "#9a9a9a", "#a3a3a3", "#7c7c7c"
PTFE, COLLET = "#b9bcc2", "#4a4a4a"
# The STEP's z of the duct feet's underside; every height below is quoted from the STEP and moved by it.
FEET = 1.1
# The cowl sits this far behind the tool's front plate.
COWL_BACK = 5.2
MOTOR_AXIS, MOTOR_R, MOTOR_Y = (0.15, 97.7), 18.2, (44.4, 67.9)
FIN_X = (-3.2, 2.3)
# The fin in side view, (y, z): straight up from the plate's top, sloping back to the filament block.
FIN_PROFILE = [(0.0, 66.0), (31.2, 66.0), (31.2, 112.0), (22.2, 112.0), (12.0, 109.0), (0.0, 104.0)]
FILAMENT_BLOCK = ((-6.0, 5.5), (22.2, 33.5), (112.0, 125.3))
COLLET_Y = 27.8
TIP = db.TIP


def _pt(x, z):
    return (x * MM, (z - FEET) * MM)


def _outline(points):
    return [_pt(x, z) for x, z in points]


def _ys(y0, y1):
    return y0 * MM, y1 * MM


class _Behind(Drawing):
    """Draws everything a fixed distance further back, so the Dragon Burner cowl sits behind the tool."""

    def __init__(self, scene, tier, dy, dz):
        super().__init__(scene, tier)
        self.dy, self.dz = dy, dz

    def facet(self, pts, color, **kw):
        super().facet([(x, y + self.dy, z + self.dz) for x, y, z in pts], color, **kw)


def _slab_x(d, profile, x0, x1, color):
    """A plate standing across the head's depth: profile is its (y, z) outline, x0..x1 its thickness."""
    n = len(profile)
    area = sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(profile, profile[1:] + profile[:1]))
    strips = []
    for i in range(n):
        (ya, za), (yb, zb) = profile[i], profile[(i + 1) % n]
        # Outward normal of the edge in the (y, z) plane.
        ny, nz = (zb - za, -(yb - ya)) if area > 0 else (-(zb - za), yb - ya)
        if ny * d.camera.view[1] + nz * d.camera.view[2] > 0:
            strips.append([(x0, ya, za), (x1, ya, za), (x1, yb, zb), (x0, yb, zb)])
    strips.sort(key=lambda q: sum(p[0] * d.camera.view[0] + p[1] * d.camera.view[1] + p[2] * d.camera.view[2] for p in q))
    for q in strips:
        d.facet(q, color)
    d.facet([(x1, y, z) for y, z in profile], color)


def _rounded_top(z0):
    """The cowl's section from z0 up: its outer top corners rounded over, the same round from front to back."""
    w, r = db.HALF_WIDTH / MM, 11.0
    corner = [(w - r + r * math.cos(math.pi / 2 * i / 6), 68.5 - r + r * math.sin(math.pi / 2 * i / 6)) for i in range(7)]
    return _outline([(-w, z0), (w, z0)] + corner + [(-x, z) for x, z in reversed(corner)])


def _cowl_top(d):
    """The cowl runs its full depth above the blowers, behind the cap, rounded over as the cap is."""
    with d.scene.painted("main"):
        d.solid(_rounded_top(45.1), *_ys(COWL_BACK + 14.0, 43.4), COWL)


def _cap(d):
    """The cap over the blowers, flush with the tool plate's top."""
    with d.scene.painted("main"):
        d.solid(_rounded_top(52.0), *_ys(COWL_BACK, COWL_BACK + 14.0), COWL, bevel=1.0 * MM)


def _side_vent(d):
    """The square opening over each blower's intake, toward the front of the cowl's side."""
    x = db.HALF_WIDTH + 0.0005
    d.facet([(x, (COWL_BACK + 3.0) * MM, (36.0 - FEET) * MM), (x, (COWL_BACK + 15.0) * MM, (36.0 - FEET) * MM),
             (x, (COWL_BACK + 15.0) * MM, (46.5 - FEET) * MM), (x, (COWL_BACK + 3.0) * MM, (46.5 - FEET) * MM)], HOLE,
            amb=0.9, dif=0.2, spec=0.0)


def _screw(d, x, z, y, r=1.8):
    """A cap screw: its head inside a rim that catches the light."""
    d.disc(x * MM, (z - FEET) * MM, r * MM, y, SCREW_RING, sides=12)
    d.disc(x * MM, (z - FEET) * MM, r * 0.7 * MM, y - 0.0004, SCREW_HEAD, sides=12)


def _motor(d):
    ax, az = MOTOR_AXIS
    db._axial_cylinder(d, ax * MM, (az - FEET) * MM, MOTOR_R * MM, *_ys(*MOTOR_Y), MOTOR)
    d.face(_outline([(ax + MOTOR_R * math.cos(2 * math.pi * i / 28), az + MOTOR_R * math.sin(2 * math.pi * i / 28)) for i in range(28)]), MOTOR_Y[0] * MM, MOTOR_END)
    back = [(-25.1, 68.5), (28.9, 68.5), (28.9, 93.0), (36.1, 97.0), (36.1, 101.0), (33.5, 103.5), (-2.0, 103.5), (-20.4, 106.0), (-25.1, 101.0)]
    with d.scene.painted("panels"):
        d.solid(rounded(_outline(back), 1.2 * MM), *_ys(40.5, 50.5), FEEDER)


def _gear(d):
    """The drive gear behind the lever, its teeth showing over the lever's top."""
    cx, cz, r = 14.0, 113.0, 9.0
    teeth = []
    for i in range(48):
        rr = r + (0.9 if i % 2 else 0.0)
        t = 2 * math.pi * i / 48
        teeth.append((cx + rr * math.cos(t), cz + rr * math.sin(t)))
    d.solid(_outline(teeth), *_ys(30.0, 34.0), FEEDER)


def _feeder_left(d):
    """The left feeder plate: rounded, its foot stepped in, a rounded triangular window and three screws round it."""
    plate = [(-17.0, 74.0), (-12.0, 70.0), (5.0, 70.0), (5.0, 108.0), (-17.0, 108.0)]
    with d.scene.painted("panels"):
        d.solid(rounded(_outline(plate), 2.5 * MM), *_ys(19.3, 41.0), FEEDER, bevel=0.6 * MM)
    window = rounded(_outline([(-12.0, 104.0), (-1.0, 104.0), (-4.0, 92.0), (-9.0, 92.0)]), 2.0 * MM)
    d.face(window, 19.3 * MM - 0.0005, HOLE, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for x, z in ((-14.5, 101.0), (2.5, 101.0), (-13.5, 76.5)):
            _screw(d, x, z, 19.3 * MM - 0.0006)


def _lever(d):
    """The spiral-cut lever over the right of the feeder, the idler arm across the top, spring and knob."""
    y0 = 16.8
    arm = [(10.0, 104.0), (42.0, 104.0), (42.0, 111.0), (10.0, 111.0)]
    with d.scene.painted("accent"):
        d.solid(rounded(_outline(arm), 1.0 * MM), *_ys(18.5, 24.0), ARM, bevel=0.5 * MM)
    # The spring along x under the lever's right, the knurled knob on its outer end: the knob turns on the same
    # axis, so it lies flat against the head's side, its face seen from the side and its edge from the front.
    db._cylinder_x(d, 22.0 * MM, (87.0 - FEET) * MM, 2.3 * MM, 23.0 * MM, 30.5 * MM, SPRING, SPRING, n=10)
    db._cylinder_x(d, 22.0 * MM, (87.0 - FEET) * MM, 4.0 * MM, 30.5 * MM, 33.5 * MM, KNOB, kit.shift(KNOB, 20), n=18)
    lever = [(10.0, 112.0), (14.0, 116.0), (27.0, 116.0), (30.5, 112.0), (30.5, 92.0), (24.0, 76.0), (15.0, 76.0), (10.0, 84.0)]
    with d.scene.painted("panels"):
        d.solid(rounded(_outline(lever), 2.0 * MM), *_ys(y0, y0 + 3.5), LEVER, bevel=0.5 * MM)
    # The spiral cut through it: an open ring round a boss.
    face = y0 * MM - 0.0005
    d.disc(20.5 * MM, (96.0 - FEET) * MM, 6.0 * MM, face, HOLE, sides=24, amb=0.9, dif=0.2, spec=0.0)
    with d.scene.painted("panels"):
        d.disc(20.5 * MM, (96.0 - FEET) * MM, 3.4 * MM, face - 0.0003, LEVER, sides=20)
    if d.detail:
        with d.scene.painted("panels"):
            d.face(_outline([(20.5 + 2.0, 96.0 + 2.0), (27.0, 103.0), (25.5, 104.5), (19.0, 98.0)]), face - 0.0004, LEVER)
        d.disc(20.5 * MM, (96.0 - FEET) * MM, 1.3 * MM, face - 0.0005, HOLE, sides=12)
        _screw(d, 38.5, 107.5, 18.5 * MM - 0.0006)
    # The foot bar under the lever: two button screws and a steel pin.
    foot = [(7.0, 66.0), (30.5, 66.0), (30.5, 73.0), (7.0, 73.0)]
    with d.scene.painted("accent"):
        d.solid(rounded(_outline(foot), 2.5 * MM), *_ys(18.8, 25.3), ARM, bevel=0.5 * MM)
    if d.detail:
        for x in (20.0, 26.0):
            _screw(d, x, 69.5, 18.8 * MM - 0.0006)
        d.disc(13.0 * MM, (70.5 - FEET) * MM, 1.2 * MM, 18.8 * MM - 0.0006, MAGNET, sides=12)


def _fin_hexes(d):
    """The hex windows through the fin, a staggered grid kept clear of its edges."""
    def top(y):
        return 104.0 + 5.0 * y / 12.0 if y < 12.0 else 109.0 + 3.0 * (y - 12.0) / 10.2

    for row, z in enumerate((72.5, 79.0, 85.5, 92.0, 98.5)):
        for y in ((4.6, 13.6, 22.6) if row % 2 == 0 else (9.1, 18.1, 27.1)):
            if y + 2.6 < 31.2 and z + 2.6 < top(y):
                hexagon = [(y + 2.4 * math.cos(math.pi * i / 3), z + 2.4 * math.sin(math.pi * i / 3)) for i in range(6)]
                d.facet([((FIN_X[1] + 0.05) * MM, hy * MM, (hz - FEET) * MM) for hy, hz in hexagon], HOLE)


def _tool(d):
    """The hot end's plate round its fan, and its fin up to the filament block."""
    plate = [(-14.5, 9.0), (14.5, 9.0), (16.5, 11.0), (16.5, 65.5), (15.0, 67.0), (3.5, 67.0), (3.5, 70.0), (-3.5, 70.0), (-3.5, 67.0), (-15.0, 67.0), (-16.5, 65.5), (-16.5, 11.0)]
    with d.scene.painted("accent"):
        d.solid(_outline(plate), *_ys(0.0, COWL_BACK), TOOL, bevel=0.5 * MM)
    front = -0.0005
    d.fan(0.0, (32.0 - FEET) * MM, 13.6 * MM, front, ring=FAN_WELL, blade=FAN_BLADE, hub=FAN_HUB_RING)
    d.disc(0.0, (32.0 - FEET) * MM, 3.4 * MM, front - 0.003, FAN_HUB, sides=20, amb=0.9, dif=0.4)
    for x in (-12.0, 12.0):
        for z in (19.0, 43.0):
            d.disc(x * MM, (z - FEET) * MM, 2.0 * MM, front - 0.0004, MAGNET, sides=14)
    d.face(_outline([(-4.5, 49.0), (4.5, 49.0), (4.5, 56.0), (-4.5, 56.0)]), front, HOLE, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for x in (-8.5, 8.5):
            _screw(d, x, 55.0, front - 0.0004)
        for x in (-7.5, 7.5):
            _screw(d, x, 12.0, front - 0.0004)
        d.face(_outline([(-3.5, 10.0), (3.5, 10.0), (3.5, 15.0), (-3.5, 15.0)]), front, HOLE, amb=0.9, dif=0.2, spec=0.0)
        for x in (-11.5, 11.5):
            d.disc(x * MM, (62.0 - FEET) * MM, 1.1 * MM, front, HOLE, sides=10)
        for x0, x1 in ((-6.0, -1.5), (1.5, 6.0)):
            d.face(_outline([(x0, 61.0), (x1, 61.0), (x1, 63.5), (x0, 63.5)]), front, HOLE)
    with d.scene.painted("accent"):
        _slab_x(d, [(y * MM, (z - FEET) * MM) for y, z in FIN_PROFILE], FIN_X[0] * MM, FIN_X[1] * MM, TOOL)
    if d.detail:
        _fin_hexes(d)
    # The filament's tube runs up the fin's front edge, in front of the feeder, to the top of the head.
    d.tube(4.2 * MM, 1.6 * MM, (67.0 - FEET) * MM, (125.3 - FEET) * MM, 1.6 * MM, PTFE)
    (x0, x1), (y0, y1), (z0, z1) = FILAMENT_BLOCK
    with d.scene.painted("accent"):
        d.solid(rounded(_outline([(x0, z0), (x1, z0), (x1, z1), (x0, z1)]), 1.0 * MM), *_ys(y0, y1), TOOL, bevel=0.5 * MM)
    d.collet(0.0, COLLET_Y * MM, (z1 - FEET) * MM, color=COLLET)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    db.draw_nozzle_tip(d, TIP)
    _cowl_top(d)
    db.draw_cowl(_Behind(scene, tier, COWL_BACK * MM, 0.0), front_plate=False, body=COWL, cap=False, intake=(25.0 * MM, 13.0 * MM), blower=BLOWER,
                 region="main")
    _side_vent(d)
    _cap(d)
    _motor(d)
    _gear(d)
    _feeder_left(d)
    _lever(d)
    _tool(d)


HEAD = HeadDef("medusahc", "MEDUSAHC", draw_art, TIP, entry=(0.0, COLLET_Y * MM, (FILAMENT_BLOCK[2][1] - FEET) * MM + 0.035), size=1.29)
