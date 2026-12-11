# SPDX-License-Identifier: GPL-3.0-or-later
"""Flashforge VDS: a standalone two-chamber dryer. Each spool stands side-on under its own
arched smoked lid on one black base; the display sits on the base's left front only."""
from pathlib import Path

from .. import kit, spool
from ..kit import TrayShellDef, UnitDef

# 400 x 281 x 248 mm at 0.002475 per mm, so a 202 mm spool is the kit's 0.25 radius.
MM = 0.25 / 101
W, D, H = 400 * MM, 281 * MM, 248 * MM
PLINTH_Z, BODY_Z = 0.018, 121 * MM
GAP = 0.004
LID_Y0, LID_Y1 = 0.012, D - 0.012
CHAMBERS = [(0.008, W / 2 - GAP), (W / 2 + GAP, W - 0.008)]
SPOOL_Y, SPOOL_Z, SPOOL_R = D / 2, 135 * MM, 0.25
BODY, PLINTH, FLOOR = "#232428", "#151619", "#0d0e10"
PANEL, SCREEN, READOUT = "#2d2f34", "#0a0b0d", "#d8dbdf"
SMOKE, EDGE = "#24282e", "#9aa0a8"
LATCH, LATCH_EDGE = "#c4c7cc", "#7d8188"
TRAY_PX_PER_UNIT = 46.2 / SPOOL_R
_REPO = Path(__file__).resolve().parents[3]


def _lid_profile():
    return kit.arch_profile(LID_Y0, LID_Y1, BODY_Z, H, flat=0.2, riser=0.04)


def draw_art(sc, colors, tier):
    detail = tier == "full"
    thick = 1 if detail else 3
    c = spool.spool_constants(_REPO)
    cam = sc.camera
    prof = _lid_profile()
    foot = kit.fillet([(0, 0), (0, D), (W, D), (W, 0)], [0.025] * 4, closed=True, steps=6)[::-1]
    plinth = kit.fillet([(0.02, 0.012), (0.02, D - 0.02), (W - 0.02, D - 0.02), (W - 0.02, 0.012)], [0.015] * 4, closed=True, steps=6)[::-1]

    sc.poly([(0.0, 0.02, 0), (W + 0.03, 0.02, 0), (W + 0.03, D + 0.03, 0), (0, D + 0.03, 0)], "#000", 0.55, blur=True)
    for x0, x1 in CHAMBERS:
        kit.lid_back(sc, prof, x0, x1, SMOKE, 0.7, 0.62)
        sc.poly([(x0, LID_Y0, BODY_Z), (x1, LID_Y0, BODY_Z), (x1, LID_Y1, BODY_Z), (x0, LID_Y1, BODY_Z)], FLOOR)

    for lane, ((x0, x1), col) in enumerate(zip(CHAMBERS, colors)):
        spool.draw_spool(sc, ((x0 + x1) / 2, SPOOL_Y, SPOOL_Z), SPOOL_R, col, c, lane, detail=detail)

    sc.layer = "front"
    sc.prism(plinth, 0.0, PLINTH_Z, PLINTH, amb=0.7, dif=0.45, spec=0)
    sc.prism(foot, PLINTH_Z, BODY_Z, BODY, amb=0.66, dif=0.5, spec=0.12, power=20)
    y = -0.002
    # The display panel covers the base's left front only; the right half is plain.
    px0, px1 = 0.022, 0.29
    sc.poly(kit.rrect_front(px0, px1, PLINTH_Z + 0.014, BODY_Z - 0.012, 0.01, y), kit.shade(cam, PANEL, (0, -1, 0), amb=0.7, dif=0.45, spec=0), 1.0, stroke="#3d4046", sw=0.002 * thick)
    sc.poly(kit.rrect_front(px0 + 0.04, px1 - 0.05, BODY_Z - 0.115, BODY_Z - 0.04, 0.004, y - 0.001), SCREEN)
    if detail:
        for row, z in enumerate((BODY_Z - 0.062, BODY_Z - 0.09)):
            for x0, x1 in ((0.083, 0.115), (0.13, 0.162), (0.177, 0.222)):
                sc.poly(kit.rrect_front(x0, x1, z, z + 0.014, 0.002, y - 0.002), READOUT, 0.85)
        for x in (0.09, 0.13, 0.17, 0.21):
            sc.poly(kit.rrect_front(x - 0.006, x + 0.006, BODY_Z - 0.16, BODY_Z - 0.148, 0.003, y - 0.002), READOUT, 0.6)
    sc.line([(0.0, 0.0, BODY_Z), (W, 0.0, BODY_Z), (W, D, BODY_Z)], "#55585f", 0.003 * thick)

    # Each chamber's latch tab stands on the base's top front edge, toward its right.
    for x0, x1 in CHAMBERS:
        lx0, lx1 = x0 + (x1 - x0) * 0.62, x0 + (x1 - x0) * 0.86
        sc.poly(kit.rrect_front(lx0, lx1, BODY_Z - 0.03, BODY_Z + 0.006, 0.01, y - 0.003), kit.shade(cam, LATCH, (0, -1, 0), amb=0.8, dif=0.4, spec=0), 1.0, stroke=LATCH_EDGE, sw=0.002 * thick)
        if detail:
            sc.poly(kit.rrect_front(lx1 - 0.035, lx1 - 0.012, BODY_Z - 0.017, BODY_Z - 0.008, 0.002, y - 0.004), "#4a4d53", 0.8)

    for x0, x1 in CHAMBERS:
        kit.lid_front(sc, prof, x0, x1, SMOKE, 0.42 if detail else 0.32, 0.36 if detail else 0.26)
        sc.line([(x1, y1, z) for y1, z in prof], EDGE, 0.004 * thick, 0.7)
        sc.line([(x0, y1, z) for y1, z in prof[: len(prof) // 2]], EDGE, 0.003 * thick, 0.45)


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
        panel=int(PANEL[1:], 16),
        rail=0x55585F,
        accent=int(LATCH[1:], 16),
    )


UNIT = UnitDef("ff_vds", 2, draw_art, _tray_shell())

# A dryer: each chamber's filament leaves on its own and nothing merges.
UNIT.tray.combiner = "none"
