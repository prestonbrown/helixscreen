# SPDX-License-Identifier: GPL-3.0-or-later
"""Snapmaker U1 SnapSwap: the head on the carriage.

A black head body with the white shroud as a block over its front: broadly bevelled corners, a
rounded top front edge, the Snapmaker logo over a round yellow fan, and a seam near its foot.
The white block's top face ends where the black deck begins; the deck carries the orange
release lever in a slot at its left edge, screw holes, the gray filament tube's collar and the
black cable's clip behind it. Each head has its own spool and path, so the drawing shows no
hub, selector or spool.

The shroud's outline and fan are the toolhead art's (heads/snapmaker_u1.py), in its units.
"""
import math

from ..head import Drawing, lofted_cover, rounded, wordmark
from ..heads import snapmaker_u1 as u1
from ..kit import TrayShellDef, UnitDef

# Measured off the photos against the shroud's 0.6 width: the head is about 1.0 deep, the white
# front block a little over half of that and the black deck the rest, level with the white top.
DEPTH = 1.0
SHROUD_DEPTH = 0.55
ROUND = 0.12  # the radius of the shroud's top front edge
BODY, TOP_FACE, HOLE = "#2b2c30", "#1d1e21", "#0f1012"
FAN_Z, LOGO_Z = 0.41, 0.63  # the fan sits low on the shroud, the logo just above it
TUBE, CABLE, CLIP = "#a9adb2", "#1a1a1d", "#232428"
TUBE_W, CABLE_W = 0.065, 0.045
COLLAR_X, COLLAR_Y = 0.04, 0.8
CLIP_X, CLIP_Y = -0.1, 0.92
SLOT_Y0, SLOT_Y1 = 0.6, 0.74  # the lever's slot, at the deck's left edge just behind the white
SCREWS = [(-0.2, 0.88), (-0.02, 0.62), (0.2, 0.7)]
RISE = 0.42  # how far the tube and cable climb over the top before they bend back


def _lean(z):
    """The shroud's face, upright until it rounds back over its top front edge."""
    over = z - (u1.TOP - ROUND)
    return ROUND - math.sqrt(max(0.0, ROUND * ROUND - over * over)) if over > 0 else 0.0


def _tube_path(x, y, z):
    """Up from (x, y, z), then back over the head."""
    return [(x, y, z), (x, y, z + RISE * 0.6), (x, y + 0.04, z + RISE * 0.9), (x, y + 0.16, z + RISE * 1.08),
            (x, y + 0.34, z + RISE * 1.18)]


def _deck(d):
    """The black deck behind the white block and everything on it."""
    z = u1.TOP + 0.001
    w = u1.HALF_WIDTH
    d.scene.poly([(x, y, z) for x, y in rounded([(-w, SHROUD_DEPTH), (w, SHROUD_DEPTH), (w, DEPTH), (-w, DEPTH)], 0.04)], TOP_FACE)
    d.facet([(-0.24, SLOT_Y0, z + 0.001), (-0.1, SLOT_Y0, z + 0.001), (-0.1, SLOT_Y1, z + 0.001), (-0.24, SLOT_Y1, z + 0.001)],
            HOLE, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for x, y in SCREWS:
            d.facet([(x + 0.03 * math.cos(a), y + 0.03 * math.sin(a), z + 0.001) for a in (2 * math.pi * i / 12 for i in range(12))],
                    HOLE, amb=0.9, dif=0.2, spec=0.0)
    u1.lever(d, -0.3, SLOT_Y0, SLOT_Y1)
    d.solid([(CLIP_X - 0.06, u1.TOP), (CLIP_X + 0.06, u1.TOP), (CLIP_X + 0.06, u1.TOP + 0.07), (CLIP_X - 0.06, u1.TOP + 0.07)],
            CLIP_Y - 0.04, CLIP_Y + 0.04, CLIP)
    d.tube(COLLAR_X, COLLAR_Y, u1.TOP, u1.TOP + 0.045, 0.06, "#26272b")


def draw_art(scene, colors, tier):
    d = Drawing(scene, tier)
    scene.margin = 0.04
    w = u1.HALF_WIDTH
    scene.prism([(w, SHROUD_DEPTH), (w, DEPTH), (-w, DEPTH), (-w, SHROUD_DEPTH)], u1.BOTTOM + 0.03, u1.TOP, BODY)
    # Fewer bands on the thumbnail, where their seams would stripe the white.
    lofted_cover(d, _lean, u1._half_width, u1.CORNER_BEVEL, u1.BOTTOM, u1.TOP, SHROUD_DEPTH, u1.WHITE,
                 stations=48 if d.detail else 10)
    _deck(d)
    scene.line(_tube_path(CLIP_X, CLIP_Y, u1.TOP + 0.07), CABLE, CABLE_W)
    scene.line(_tube_path(COLLAR_X, COLLAR_Y, u1.TOP + 0.045), TUBE, TUBE_W)
    u1._fan(d, FAN_Z)
    if d.detail:
        wordmark(d, "snapmaker", 0.0, LOGO_Z, 0.034, 0.05, 0.01, "#4a4d54")
        scene.line([(-0.26, -0.001, u1.SEAM_Z), (0.26, -0.001, u1.SEAM_Z)], u1.TRIM, 0.005)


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
