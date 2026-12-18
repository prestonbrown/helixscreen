# SPDX-License-Identifier: GPL-3.0-or-later
"""Flashforge VDS: a standalone two-chamber dryer. Each chamber holds two spools side by side
on one axle under its own half-round smoked lid, on one black base. The display is on the left end, out of the camera's
view, so the front shows only each chamber's latch."""
from pathlib import Path

from .. import kit, spool
from ..kit import TrayShellDef, UnitDef

# 400 x 281 x 248 mm at 0.002475 per mm, so a 202 mm spool is the kit's 0.25 radius.
MM = 0.25 / 101
W, D, H = 400 * MM, 281 * MM, 248 * MM
SPOOL_R = 0.25
# Each lid is a half circle around its spool's axle, clearing the flange by about 6 mm; the
# axle sits at the base's top, so the base holds the spool's lower half.
LID_R = SPOOL_R + 6 * MM
PLINTH_Z, BODY_Z = 0.018, H - LID_R
GAP = 0.004
EDGE_R = 14 * MM  # the soft round where each lid's half-circle end meets its arch
SPOOL_Y, SPOOL_Z = D / 2, BODY_Z
LID_Y0, LID_Y1 = SPOOL_Y - LID_R, SPOOL_Y + LID_R
CHAMBERS = [(0.008, W / 2 - GAP), (W / 2 + GAP, W - 0.008)]
# Two 70 mm spools share each chamber's axle, a quarter of the chamber in from each end.
SPOOL_XS = [x0 + (x1 - x0) * f for x0, x1 in CHAMBERS for f in (0.27, 0.73)]
BODY, PLINTH, FLOOR = "#232428", "#151619", "#0d0e10"
SMOKE, EDGE = "#15171b", "#8d939b"
LATCH, LATCH_EDGE = "#c4c7cc", "#7d8188"
TRAY_PX_PER_UNIT = 46.2 / SPOOL_R
_REPO = Path(__file__).resolve().parents[3]


def _lid_profile():
    return kit.arch_profile(LID_Y0, LID_Y1, BODY_Z, H)


def _top(x0, x1, y0, y1):
    """A rectangle on the base's top face."""
    return [(x0, y0, BODY_Z), (x1, y0, BODY_Z), (x1, y1, BODY_Z), (x0, y1, BODY_Z)]


def draw_art(sc, colors, tier):
    detail = tier == "full"
    thick = 1 if detail else 3
    c = spool.spool_constants(_REPO)
    cam = sc.camera
    prof = _lid_profile()
    foot = kit.fillet([(0, 0), (0, D), (W, D), (W, 0)], [0.025] * 4, closed=True, steps=6)[::-1]
    plinth = kit.fillet([(0.02, 0.012), (0.02, D - 0.02), (W - 0.02, D - 0.02), (W - 0.02, 0.012)], [0.015] * 4, closed=True, steps=6)[::-1]

    sc.poly([(0.0, 0.02, 0), (W + 0.03, 0.02, 0), (W + 0.03, D + 0.03, 0), (0, D + 0.03, 0)], "#000", 0.55, blur=True)
    top = kit.shade(cam, BODY, (0, 0, 1), amb=0.66, dif=0.5, spec=0)
    sc.poly(_top(0.0, W, LID_Y1, D), top)
    for x0, x1 in CHAMBERS:
        kit.lid_back(sc, prof, x0, x1, SMOKE, 0.85, 0.8, EDGE_R)
        sc.poly(_top(x0, x1, LID_Y0, LID_Y1), FLOOR)

    for lane, (x, col) in enumerate(zip(SPOOL_XS, colors)):
        spool.draw_spool(sc, (x, SPOOL_Y, SPOOL_Z), SPOOL_R, col, c, lane, detail=detail)

    sc.layer = "front"
    # The base holds each spool's lower half: its top, up to the axles, stands in front of them.
    sc.poly(_top(0.0, W, 0.0, LID_Y0), top)
    for x0, x1 in CHAMBERS:
        sc.poly(_top(x0, x1, LID_Y0, SPOOL_Y), FLOOR)
    sc.prism(plinth, 0.0, PLINTH_Z, PLINTH, amb=0.7, dif=0.45, spec=0)
    sc.prism(foot, PLINTH_Z, BODY_Z, BODY, amb=0.66, dif=0.5, spec=0.12, power=20)
    y = -0.002
    sc.line([(0.0, 0.0, BODY_Z), (W, 0.0, BODY_Z), (W, D, BODY_Z)], "#55585f", 0.003 * thick)

    # Each chamber's latch tab stands on the base's top front edge, centered on the chamber.
    for x0, x1 in CHAMBERS:
        mid, half = (x0 + x1) / 2, (x1 - x0) * 0.12
        lx0, lx1 = mid - half, mid + half
        sc.poly(kit.rrect_front(lx0, lx1, BODY_Z - 0.03, BODY_Z + 0.006, 0.01, y - 0.003), kit.shade(cam, LATCH, (0, -1, 0), amb=0.8, dif=0.4, spec=0), 1.0, stroke=LATCH_EDGE, sw=0.002 * thick)
        if detail:
            sc.poly(kit.rrect_front(lx1 - 0.035, lx1 - 0.012, BODY_Z - 0.017, BODY_Z - 0.008, 0.002, y - 0.004), "#4a4d53", 0.8)

    for x0, x1 in CHAMBERS:
        kit.lid_front(sc, prof, x0, x1, SMOKE, 0.55 if detail else 0.4, 0.5 if detail else 0.36, EDGE_R)
        # A highlight runs along each end's round, part way in from the end cap.
        glint = kit.inset_profile(prof, EDGE_R * 0.3)
        sc.line([(x1 - EDGE_R * 0.3, y1, z) for y1, z in glint], EDGE, 0.004 * thick, 0.55)
        sc.line([(x0 + EDGE_R * 0.3, y1, z) for y1, z in glint[: len(glint) // 2]], EDGE, 0.003 * thick, 0.35)


def _tray_shell():
    return TrayShellDef(
        cheek=[(0.0, 0.0), (1.0, 0.0)],
        dome=kit.tray_profile(_lid_profile(), BODY_Z, TRAY_PX_PER_UNIT),
        back_extra_px=0.0,
        front_wall_px=BODY_Z * TRAY_PX_PER_UNIT,
        rail_px=8.0,
        cap_clearance_px=7.0,
        lid_spans_row=True,
        has_latch=True,
        body=int(BODY[1:], 16),
        panel=int(BODY[1:], 16),
        rail=0x55585F,
        accent=int(LATCH[1:], 16),
    )


UNIT = UnitDef("ff_vds", 4, draw_art, _tray_shell())

# A dryer: each chamber's filament leaves on its own and nothing merges.
UNIT.tray.combiner = "none"
