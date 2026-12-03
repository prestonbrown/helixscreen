# SPDX-License-Identifier: GPL-3.0-or-later
"""NightOwl: two Filamentalist rewinders on a boxed base, each spool riding on a pair of drums
at the front and a flanged roller held high at the back by the side plates."""
import math
from pathlib import Path

from .. import feeder, kit, spool
from ..kit import TrayShellDef, UnitDef

# Lengths are in units of the base width; SCALE turns them into the shared scale where a
# 200 mm spool has radius 0.25.
SPOOL_R = 0.25
LOCAL_R = 0.46
SCALE = SPOOL_R / LOCAL_R
W, D = 1.0, 0.92
FOOT_Z, TOP = 0.045, 0.36
FRAME, PANEL, DECK, PLATE, RUBBER = "#1d2f55", "#14171f", "#a9afba", "#3b3f48", "#2e2f33"
DRUM, SHEEN = "#2b2d33", "#5c606b"
CENTERS = [0.26, 0.74]
# Each lane is a drum, a pod and a drum; a spool's flanges ride on the two drums.
LANE_HALF, POD_HALF = 0.21, 0.062
FLANGE_K, FLANGE_W = 1.08, 0.01
BASE_TOP = TOP + 0.045
ROLLER_Y, ROLLER_R = 0.19, 0.155
ROLLER_Z = BASE_TOP + ROLLER_R * FLANGE_K + 0.006
SPOOL_Y = 0.49
REAR_Y, REAR_R = 0.82, 0.06
SPOOL_Z = ROLLER_Z + math.sqrt((LOCAL_R + ROLLER_R) ** 2 - (SPOOL_Y - ROLLER_Y) ** 2)
REAR_Z = SPOOL_Z - math.sqrt((LOCAL_R + REAR_R) ** 2 - (REAR_Y - SPOOL_Y) ** 2)
TRAY_PX_PER_UNIT = 46.2 / LOCAL_R
_REPO = Path(__file__).resolve().parents[3]


def _plate_profile():
    """The side plates: low over the drums at the front, rising to carry the rear roller."""
    points = [
        (0.04, TOP),
        (0.04, ROLLER_Z),
        (0.36, ROLLER_Z + 0.025),
        (0.6, ROLLER_Z + 0.065),
        (REAR_Y, REAR_Z + REAR_R + 0.01),
        (D - 0.02, REAR_Z + 0.02),
        (D - 0.02, TOP),
    ]
    return kit.fillet(points, [0, 0.06, 0.1, 0.08, 0.04, 0.03, 0], steps=6)


def _pod_profile():
    """A pod's side: a yoke standing on the deck, open above the axle for the bearing."""
    reach = ROLLER_R * 0.72
    pts = [(ROLLER_Y - reach, TOP), (ROLLER_Y - reach, ROLLER_Z + 0.03), (ROLLER_Y + reach, ROLLER_Z + 0.03), (ROLLER_Y + reach, TOP)]
    return kit.fillet(pts, [0, 0.05, 0.05, 0], closed=True, steps=6)


def _side_plate(sc, x0, x1, plate, cam, near, thick):
    """A black side arc with its thickness showing along the top edge."""
    with sc.painted("accent"):
        sc.extrude_x(plate, x0, x1, PLATE, 1.0, front=True)
        sc.poly([(x1, y, z) for y, z in plate], kit.shade(cam, PLATE, (1, 0, 0), amb=1.0, dif=0.5, spec=0))
        sc.line([(x1, y, z) for y, z in plate], SHEEN, 0.004 * thick, 0.8)
    if near:
        sc.poly([(x1 + 0.001, y, z) for y, z in kit.circle_yz(REAR_Y, REAR_Z, 0.018, n=12)], "#6c7079")


def _bearing(sc, xc, detail):
    """The steel bearing clamped in the pod's yoke, its outer race showing above the pod."""
    half, r = POD_HALF * 0.62, ROLLER_R * 0.88
    sc.extrude_x(kit.circle_yz(ROLLER_Y, ROLLER_Z, r), xc - half, xc + half, "#b9bdc4", 1.0, front=False)
    sc.poly([(xc + half, y, z) for y, z in kit.circle_yz(ROLLER_Y, ROLLER_Z, r)], "#d7dade")
    sc.poly([(xc + half, y, z) for y, z in kit.circle_yz(ROLLER_Y, ROLLER_Z, r * 0.74)], "#34373d")
    if detail:
        for i in range(9):
            a = 2 * math.pi * i / 9
            sc.poly([(xc + half, y, z) for y, z in kit.circle_yz(ROLLER_Y + r * 0.62 * math.cos(a), ROLLER_Z + r * 0.62 * math.sin(a), r * 0.09, n=8)], "#c6c9cf")


def _drive(sc, xc, detail):
    """One lane's drive: two black drums butted against a pod between them."""
    # The drums are rubber; their flanges and hubs are printed with the frame.
    rim = {"flange_k": FLANGE_K, "flange_w": FLANGE_W, "sheen": SHEEN, "end_face": "#101116", "end_hub": FRAME, "solid": True, "flange_region": "main"}
    inner = POD_HALF + FLANGE_W + 0.004
    kit.roller(sc, xc - LANE_HALF, xc - inner, ROLLER_Y, ROLLER_Z, ROLLER_R, DRUM, FRAME, **rim)
    _bearing(sc, xc, detail)
    with sc.painted("main"):
        feeder.solid(sc, _pod_profile(), xc - POD_HALF, xc + POD_HALF, FRAME)
    if detail:
        collet = (xc, ROLLER_Y - ROLLER_R * 0.72 - 0.002)
        feeder.disc(sc, collet[0], collet[1], ROLLER_Z - 0.03, 0.026, "#c6c9cf")
        feeder.disc(sc, collet[0], collet[1] - 0.001, ROLLER_Z - 0.03, 0.016, "#6f9fdc")
    kit.roller(sc, xc + inner, xc + LANE_HALF, ROLLER_Y, ROLLER_Z, ROLLER_R, DRUM, FRAME, **rim)


def draw_art(scene, colors, tier):
    sc = kit.ScaledScene(scene, SCALE)
    detail = tier == "full"
    thick = 1 if detail else 3
    c = spool.spool_constants(_REPO)
    cam = sc.camera
    plate = _plate_profile()
    foot = kit.fillet([(0, 0), (0, D), (W, D), (W, 0)], [0.05] * 4, closed=True, steps=6)[::-1]
    sc.poly([(0.02, 0.02, 0), (W + 0.04, 0.02, 0), (W + 0.04, D + 0.03, 0), (0.02, D + 0.03, 0)], "#000", 0.5, blur=True)
    sc.poly([(0.0, 0.0, TOP), (W, 0.0, TOP), (W, D, TOP), (0.0, D, TOP)], DECK)
    _side_plate(sc, 0.0, 0.03, plate, cam, False, thick)
    with sc.painted("main"):
        for xc in CENTERS:
            kit.roller(sc, xc - LANE_HALF, xc + LANE_HALF, REAR_Y, REAR_Z, REAR_R, FRAME, FRAME, flange_k=1.7, solid=True)
    for lane, (xc, col) in enumerate(zip(CENTERS, colors)):
        spool.draw_spool(scene, (xc * SCALE, SPOOL_Y * SCALE, SPOOL_Z * SCALE), SPOOL_R, col, c, lane, detail=detail)

    scene.layer = "front"
    for cx, cy in ((0.06, 0.06), (W - 0.06, 0.06)):
        pad = [(cx - 0.05, cy - 0.05), (cx - 0.05, cy + 0.05), (cx + 0.05, cy + 0.05), (cx + 0.05, cy - 0.05)][::-1]
        sc.prism(pad, 0.0, FOOT_Z, "#101112", amb=0.9, dif=0.4, spec=0)
    # Regions as the unit is printed: the navy base, pods, rear rollers and drum flanges (main);
    # the side plates (accent); the inset panels on the base's front and side (panels).
    with sc.painted("main"):
        sc.prism(foot, FOOT_Z, TOP, FRAME, amb=0.74, dif=0.5, spec=0.15, power=18)
    with sc.painted("panels"):
        sc.poly(kit.rrect_front(0.09, 0.91, 0.1, TOP - 0.05, 0.02, -0.002), kit.shade(cam, PANEL, (0, -1, 0), amb=0.8, dif=0.4, spec=0))
        sc.poly([(W + 0.002, 0.12, 0.1), (W + 0.002, D - 0.12, 0.1), (W + 0.002, D - 0.12, TOP - 0.05), (W + 0.002, 0.12, TOP - 0.05)], kit.shade(cam, PANEL, (1, 0, 0), amb=0.8, dif=0.4, spec=0))
    sc.line([(0.0, 0.0, TOP), (W, 0.0, TOP), (W, D, TOP)], kit.shift(DECK, 16), 0.008 * thick)
    for lane, xc in enumerate(CENTERS):
        _drive(sc, xc, detail)
        # The pod between the drums holds the lane's entry (prep) sensor.
        reach = ROLLER_R * 0.72
        kit.sensor_region(sc, lane, "prep", [(a, b, z) for a in (xc - POD_HALF, xc + POD_HALF)
                                             for b in (ROLLER_Y - reach, ROLLER_Y + reach)
                                             for z in (TOP, ROLLER_Z + 0.03)])
        if detail:
            tube = feeder.bend((xc, ROLLER_Y - ROLLER_R * 0.72 - 0.004, ROLLER_Z - 0.03), (xc, -0.06, ROLLER_Z - 0.04), (xc, -0.004, TOP - 0.16))
            sc.line(tube, "#f2f3f4", 0.011)
    _side_plate(sc, W - 0.03, W, plate, cam, True, thick)


_FRAME = int(FRAME[1:], 16)
# The tray draws the base shorter than the art so the spools above it stay in view.
_WALL = 22.0
_DRUM_PX = 14.0


def _tray_shell():
    """The base below the spools with the drums on its top edge: no walls or lid around them."""
    return TrayShellDef(
        cheek=[(0.0, 0.0), (1.0, 0.0)],
        dome=[],
        back_extra_px=0.0,
        front_wall_px=_WALL,
        rail_px=6.0,
        cap_clearance_px=9.0,
        lid_spans_row=False,
        has_latch=False,
        body=_FRAME,
        panel=int(PANEL[1:], 16),
        rail=_FRAME,
        accent=_FRAME,
        front=[
            kit.span(0, 0, 0, _WALL, _FRAME, 3, region="main"),
            kit.span(7, 7, 6, _WALL - 5, int(PANEL[1:], 16), 2, region="panels"),
            kit.lane(-19, 19, -_DRUM_PX, 0, int(RUBBER[1:], 16), 5),
            kit.lane(-3, 3, -_DRUM_PX - 3, 1, _FRAME, 1, region="main"),
        ],
        combiner="internal",
        # As the art paints them: the navy base and pods, the black inset panels.
        regions={"body": "main", "rail": "main", "accent": "main", "panel": "panels"},
        # The spools ride on the drums: the base's top edge stands at their flange bottoms.
        spool_lift_px=_WALL - 10.0,
    )


UNIT = UnitDef("night_owl", 2, draw_art, _tray_shell())
