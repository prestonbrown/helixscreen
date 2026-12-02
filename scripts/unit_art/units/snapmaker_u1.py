# SPDX-License-Identifier: GPL-3.0-or-later
"""Snapmaker U1 SnapSwap: the head on the carriage, with its filament tube and cable rising from
its top.

The head is the toolhead art's (heads/snapmaker_u1.py). Each head has its own spool and path, so
the drawing shows no hub, selector or spool.
"""
from ..head import Drawing
from ..heads import snapmaker_u1 as u1
from ..kit import TrayShellDef, UnitDef

TUBE, CABLE = "#a9adb2", "#1a1a1d"
TUBE_W, CABLE_W = 0.065, 0.045
RISE = 0.42  # how far the tube and cable climb over the top before they bend back


def _tube_path(x, y, z):
    """Up from (x, y, z), then back over the head."""
    return [(x, y, z), (x, y, z + RISE * 0.6), (x, y + 0.04, z + RISE * 0.9), (x, y + 0.16, z + RISE * 1.08),
            (x, y + 0.34, z + RISE * 1.18)]


def draw_art(scene, colors, tier):
    d = Drawing(scene, tier)
    scene.margin = 0.04
    u1.draw_head(d)
    scene.line(_tube_path(*u1.CABLE_TOP), CABLE, CABLE_W)
    scene.line(_tube_path(*u1.ENTRY), TUBE, TUBE_W)


UNIT = UnitDef(
    "snapmaker_u1",
    4,
    draw_art,
    TrayShellDef(
        cheek=[(0.0, 0.0), (1.0, 0.0)],
        dome=[],
        back_extra_px=0.0,
        front_wall_px=22.0,
        rail_px=6.0,
        cap_clearance_px=6.0,
        lid_spans_row=False,
        has_latch=False,
        body=0x2B2C30,
        panel=0x3A3B40,
        rail=0x8D9197,
        accent=0xE0772C,
        # Its spools hang outside the printer, loose: the tray under them is the plain one.
        plain_tray=True,
        combiner="per_tool",
    ),
    lane_variants=(4,),
    mounted_head=True,
)
