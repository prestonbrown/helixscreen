# SPDX-License-Identifier: GPL-3.0-or-later
"""HTLF 2 (Claymore): the four-lane cam feeder in an enclosed shell, from ArmoredTurtle's CAD.

Like the HTLF it stands in front of loose spools and holds none. The shell is one low block, 311 mm
wide, whose front bows out in plan and carries a honeycomb window under a deep top lip. Each lane has
a hex diffuser on the top, close to the front, and takes its filament in at the back. The body colors
are the HTLF's: the CAD carries none.
"""
import math

from .. import feeder, kit
from ..kit import UnitDef
from .htlf_face import BODY, LAMP, LID

# The drawing is in millimeters of the CAD, scaled to the kit's units here: one Box Turtle lane
# pitch (0.238 of a unit) is 75 mm.
K = 0.238 / 75
W, D, H = 311.0, 100.0, 96.0
BOW = 23.0
# The top is flat to here; the last stretch drops away toward the back.
TOP_DEPTH, BACK_DROP = 88.0, 23.0
# Lane centers measured from the left end: the pitch is wider across the middle.
CENTERS = [40.0, 114.0, 197.0, 272.0]
# The honeycomb window: inset from the ends, under a lip of this depth, a little above the floor.
WIN_X0, WIN_X1, WIN_Z0, WIN_Z1, WIN_R = 12.4, 298.6, 3.0, H - 17.6, 10.0
WIN_DEPTH = 8.0
HEX_W = 34.0
# The middle row's first full hexagon is centered here.
HEX_FIRST_X = 54.5
LAMP_Y, LAMP_R = 33.0, 6.5
# Where each lane's filament meets the back wall.
INLET_Z = 52.0
GROOVE = kit.scale(BODY, 0.62)
RECESS = kit.scale(BODY, 0.78)


def front_y(x):
    """The front face's depth at x: it bows out toward the middle."""
    t = 2 * x / W - 1
    return BOW * t * t


def _arc(x0, x1, n=18):
    return [(x0 + (x1 - x0) * i / n, front_y(x0 + (x1 - x0) * i / n)) for i in range(n + 1)]


def _onto_front(pts, depth=0.0):
    """(x, z) points laid on the bowed front, sunk by depth."""
    return [(x, front_y(x) + depth, z) for x, z in pts]


def _clip(a, b, x0, x1, z0, z1):
    """The part of segment a-b inside the rectangle, as two points, or None (Liang-Barsky)."""
    t0, t1 = 0.0, 1.0
    for p, q in ((-(b[0] - a[0]), a[0] - x0), (b[0] - a[0], x1 - a[0]), (-(b[1] - a[1]), a[1] - z0), (b[1] - a[1], z1 - a[1])):
        if p == 0:
            if q < 0:
                return None
            continue
        t = q / p
        if p < 0:
            t0 = max(t0, t)
        else:
            t1 = min(t1, t)
        if t0 >= t1:
            return None
    return [(a[0] + t0 * (b[0] - a[0]), a[1] + t0 * (b[1] - a[1])), (a[0] + t1 * (b[0] - a[0]), a[1] + t1 * (b[1] - a[1]))]


def _body(sc, detail):
    shade = dict(amb=0.72, dif=0.5, spec=0.1, power=16)
    # The bowed front, the left end hidden, the right end drawn with its sloped back corner.
    sc.prism(_arc(0, W), 0.0, H, BODY, **shade)
    right = [(front_y(W), 0.0), (front_y(W), H), (TOP_DEPTH, H), (D, H - BACK_DROP), (D, 0.0)]
    sc.poly([(W, y, z) for y, z in right], kit.shade(sc.camera, BODY, (1, 0, 0), amb=0.72, dif=0.5, spec=0.0))
    sc.poly([(x, y, H) for x, y in _arc(0, W)] + [(W, TOP_DEPTH, H), (0, TOP_DEPTH, H)], kit.shift(LID, 6))
    _window(sc, detail)
    for x in CENTERS:
        pts = [(x + LAMP_R * math.cos(math.pi / 6 + k * math.pi / 3), LAMP_Y + LAMP_R * math.sin(math.pi / 6 + k * math.pi / 3), H) for k in range(6)]
        sc.poly(pts, LAMP)


def _window(sc, detail):
    """The honeycomb window: a recess under the top lip, its floor tiled in hexagons."""
    outline = kit.fillet([(WIN_X0, WIN_Z0), (WIN_X1, WIN_Z0), (WIN_X1, WIN_Z1), (WIN_X0, WIN_Z1)], [WIN_R] * 4, closed=True, steps=5)
    sc.poly(_onto_front(outline, 0.0), kit.scale(BODY, 0.55))
    sc.poly(_onto_front(outline, WIN_DEPTH), RECESS)
    # The recess's left wall, which faces the camera, and its floor edge.
    sc.poly(
        [(WIN_X0, front_y(WIN_X0), WIN_Z0), (WIN_X0, front_y(WIN_X0) + WIN_DEPTH, WIN_Z0), (WIN_X0, front_y(WIN_X0) + WIN_DEPTH, WIN_Z1), (WIN_X0, front_y(WIN_X0), WIN_Z1)],
        kit.scale(BODY, 0.7),
    )
    if not detail:
        return
    # Pointy-topped hexagons in staggered rows around the window's middle row; only the edges
    # that lie inside the window are drawn.
    r = HEX_W / math.sqrt(3)
    mid = (WIN_Z0 + WIN_Z1) / 2
    for row in range(-3, 4):
        z = mid + row * 1.5 * r
        x = HEX_FIRST_X + (HEX_W / 2 if row % 2 else 0.0) - 2 * HEX_W
        while x < WIN_X1 + HEX_W:
            ring = [(x + r * math.cos(math.pi / 6 + k * math.pi / 3), z + r * math.sin(math.pi / 6 + k * math.pi / 3)) for k in range(6)]
            for a, b in zip(ring, ring[1:] + ring[:1]):
                cut = _clip(a, b, WIN_X0 + 2, WIN_X1 - 2, WIN_Z0 + 2, WIN_Z1 - 2)
                if cut:
                    sc.line(_onto_front(cut, WIN_DEPTH + 0.5), GROOVE, 1.4, 0.9)
            x += HEX_W
    # The top lip's shadow on the window.
    sc.poly(
        _onto_front([(WIN_X0 + WIN_R, WIN_Z1 - 5), (WIN_X1 - WIN_R, WIN_Z1 - 5), (WIN_X1 - WIN_R, WIN_Z1), (WIN_X0 + WIN_R, WIN_Z1)], WIN_DEPTH + 0.3),
        "#000",
        0.25,
    )


def draw_art(scene, colors, tier):
    """The shell with a short filament stub entering each lane at the back; no spools.

    The stubs stand behind the shell, so the shell is drawn over them in the front layer.
    """
    sc = kit.ScaledScene(scene, K)
    width = (feeder.TUBE_FULL if tier == "full" else feeder.TUBE_THUMB) / K
    for lane, (x, col) in enumerate(zip(CENTERS, colors)):
        feeder.tube(sc, feeder.bend((x, D, INLET_Z), (x, D + 45, INLET_Z), (x, D + 90, INLET_Z + 55)), col, lane, width)
    scene.layer = "front"
    _body(sc, tier == "full")


UNIT = UnitDef("claymore", 4, draw_art, feeder.tray_strip(int(BODY[1:], 16), int(LID[1:], 16)))
UNIT.tray.combiner = "external"
