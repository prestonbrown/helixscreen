# SPDX-License-Identifier: GPL-3.0-or-later
"""Snapmaker U1: a deep black head with a white shroud as a block over its front.

The shroud has broadly bevelled corners, a rounded top front edge, the Snapmaker logo over a
round yellow fan, and a seam near its foot. Its top face ends where the black deck begins: the
deck carries the orange release lever in a slot at its left edge, screw holes, the filament
tube's collar and the cable's clip behind it. The unit drawing (units/snapmaker_u1.py) draws the
same head.
"""
import math

import dataclasses

from .. import kit
from ..head import Drawing, HeadDef, circle, lofted_cover, rounded, wordmark

WHITE, TRIM, BODY, DECK, HOLE, ORANGE = "#ececea", "#cfcfcc", "#2b2c30", "#1d1e21", "#0f1012", "#e0772c"
FAN_CORE, FAN_BLADES, FAN_HUB = "#e7b622", "#a88213", "#d4a21c"  # the fan is yellow
# Measured off the photos against the shroud's 0.6 width: the head is about 1.0 deep and 0.95
# tall. Seen from the side the white is an upside-down L: the top runs back 0.55 of the depth
# and comes down the side as a band 0.35 of the height; the front wraps the corner as a column
# 0.33 of the depth, full height. The rest of the side is the black core and body.
HALF_WIDTH, DEPTH, BOTTOM, TOP = 0.3, 1.0, 0.05, 1.0
SHROUD_DEPTH = 0.55
COLUMN_DEPTH = 0.33
BAND_Z = TOP - 0.35 * (TOP - BOTTOM)
ROUND = 0.12  # the radius of the shroud's top front edge
CORNER_BEVEL = 0.06  # the front turns into the side walls over a tight round
# Measured down the front view (547c744d) from the white's top edge: the logo's centre 36% down,
# the fan opening's centre 65% down and about 0.6 of the face wide, the seam 83% down.
FAN_Z, SEAM_Z = 0.39, 0.21
OPENING_R, FAN_R, FAN_INSET = 0.17, 0.135, 0.1  # the round opening, and the fan set deep behind it
LOGO_Z, LOGO_LETTER_W, LOGO_LETTER_H, LOGO_GAP = 0.633, 0.034, 0.05, 0.01
COLLAR = (0.04, 0.8)
CLIP = (-0.1, 0.92)
SLOT_Y0, SLOT_Y1 = 0.62, 0.76  # the lever's slot, at the deck's left edge, clear behind the white
SCREWS = [(-0.2, 0.88), (-0.02, 0.62), (0.2, 0.7)]
# The nozzle shows through a notch under the white block, centred, just behind its front edge.
TIP = (0.0, 0.3, 0.02)
ENTRY = (COLLAR[0], COLLAR[1], TOP + 0.045)
CABLE_TOP = (CLIP[0], CLIP[1], TOP + 0.07)


def _lean(z):
    """The shroud's face, upright until it rounds back over its top front edge."""
    over = z - (TOP - ROUND)
    return ROUND - math.sqrt(max(0.0, ROUND * ROUND - over * over)) if over > 0 else 0.0


def _half_width(z):
    """One width top to bottom, easing only at the very top and bottom edges."""
    edge = min(z - BOTTOM, TOP - z)
    return HALF_WIDTH - 0.02 * max(0.0, 1 - edge / 0.05) ** 2


def _lever(d, x, y0, y1):
    """The orange release lever: a thin tab standing in its slot at the top's left edge, its long
    side running front to back and its grip face turned outward, rising over the top."""
    outline = [(x + 0.01, TOP), (x + 0.055, TOP), (x + 0.055, TOP + 0.065), (x + 0.02, TOP + 0.06), (x, TOP + 0.03)]
    d.solid(rounded(outline, 0.02), y0, y1, ORANGE)


def _deck(d):
    """The black deck behind the white block and everything on it."""
    z = TOP + 0.001
    w = HALF_WIDTH
    d.scene.poly([(x, y, z) for x, y in rounded([(-w, SHROUD_DEPTH), (w, SHROUD_DEPTH), (w, DEPTH), (-w, DEPTH)], 0.04)], DECK)
    d.facet([(-0.24, SLOT_Y0, z + 0.001), (-0.1, SLOT_Y0, z + 0.001), (-0.1, SLOT_Y1, z + 0.001), (-0.24, SLOT_Y1, z + 0.001)],
            HOLE, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for x, y in SCREWS:
            d.facet([(x + 0.03 * math.cos(a), y + 0.03 * math.sin(a), z + 0.001) for a in (2 * math.pi * i / 12 for i in range(12))],
                    HOLE, amb=0.9, dif=0.2, spec=0.0)
    _lever(d, -0.3, SLOT_Y0, SLOT_Y1)
    cx, cy = CLIP
    d.solid([(cx - 0.06, TOP), (cx + 0.06, TOP), (cx + 0.06, CABLE_TOP[2]), (cx - 0.06, CABLE_TOP[2])], cy - 0.04, cy + 0.04, "#232428")
    d.tube(COLLAR[0], COLLAR[1], TOP, ENTRY[2], 0.06, "#26272b")


def _inside(p, a, b):
    return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]) >= 0


def _clip(poly, window):
    """poly cut to the convex window, both screen points (Sutherland-Hodgman); window's corners run
    so that its inside is on the left of each edge."""
    out = list(poly)
    for a, b in zip(window, window[1:] + window[:1]):
        src, out = out, []
        for p, q in zip(src, src[1:] + src[:1]):
            pi, qi = _inside(p, a, b), _inside(q, a, b)
            if pi != qi:
                dx, dy, ex, ey = q[0] - p[0], q[1] - p[1], b[0] - a[0], b[1] - a[1]
                t = ((a[0] - p[0]) * ey - (a[1] - p[1]) * ex) / (dx * ey - dy * ex)
                out.append((p[0] + t * dx, p[1] + t * dy))
            if qi:
                out.append(q)
        if not out:
            break
    return out


def _fan_parts(d):
    y = FAN_INSET
    d.disc(0.0, FAN_Z, FAN_R + 0.025, y, HOLE, amb=0.9, dif=0.2, spec=0.0)
    d.disc(0.0, FAN_Z, FAN_R, y - 0.001, FAN_CORE)
    if d.detail:
        for i in range(20):
            t = 2 * math.pi * i / 20
            pts = [(FAN_R * k * math.cos(t), FAN_R * k * math.sin(t)) for k in (0.72, 0.72, 0.98, 0.98)]
            w = [(0.0, -0.004), (0.0, 0.004), (0.0, 0.004), (0.0, -0.004)]
            blade = [(px - math.sin(t) * dw, y - 0.002, FAN_Z + pz + math.cos(t) * dw) for (px, pz), (_, dw) in zip(pts, w)]
            d.scene.poly(blade, FAN_BLADES)
        d.disc(0.0, FAN_Z, 0.02, y - 0.002, FAN_HUB, sides=12)


def _fan(d):
    """The fan set deep in a round opening in the shroud, centred on the front. The opening shows
    its shaded inner wall; the fan stands FAN_INSET behind the face, so the camera sees it shifted
    toward the opening's far rim, which hides the part of the fan behind it."""
    d.disc(0.0, FAN_Z, OPENING_R, -0.002, "#c6c7c2", amb=0.95, dif=0.1, spec=0.0)
    window = [d.camera.project((x, -0.002, z)) for x, z in circle(0.0, FAN_Z, OPENING_R, 48)]
    if not _inside(window[2], window[0], window[1]):
        window.reverse()
    inset = kit.Scene(d.camera)
    _fan_parts(Drawing(inset, "full" if d.detail else "thumb"))
    for item in inset.items:
        pts = _clip(item.points, window)
        if len(pts) >= 3:
            d.scene.items.append(dataclasses.replace(item, points=pts, layer=d.scene.layer))


def draw_head(d):
    """The head itself, for the toolhead art and the unit drawing alike."""
    w = HALF_WIDTH
    d.scene.prism([(w, COLUMN_DEPTH), (w, DEPTH), (-w, DEPTH), (-w, COLUMN_DEPTH)], BOTTOM + 0.03, TOP, BODY)
    # The white is lit by more ambient light than the kit's default, so its shaded side still
    # reads as white beside the black. Fewer bands on the small tier, where their seams would
    # stripe the white.
    white = {"amb": 0.82, "dif": 0.4}
    lofted_cover(d, _lean, _half_width, CORNER_BEVEL, BOTTOM, TOP, COLUMN_DEPTH, WHITE, stations=48 if d.detail else 4,
                 **white)
    # The top band: the white top running back to the deck, down the side to BAND_Z. The camera
    # sees the head's right side only.
    d.facet([(w, COLUMN_DEPTH, BAND_Z), (w, SHROUD_DEPTH, BAND_Z), (w, SHROUD_DEPTH, TOP), (w, COLUMN_DEPTH, TOP)], WHITE, **white)
    d.facet([(-w, COLUMN_DEPTH, TOP), (w, COLUMN_DEPTH, TOP), (w, SHROUD_DEPTH, TOP), (-w, SHROUD_DEPTH, TOP)], WHITE, **white)
    _deck(d)
    _fan(d)
    if d.detail:
        wordmark(d, "snapmaker", 0.0, LOGO_Z, LOGO_LETTER_W, LOGO_LETTER_H, LOGO_GAP, "#4a4d54")
        d.scene.line([(-0.26, -0.001, SEAM_Z), (0.26, -0.001, SEAM_Z)], TRIM, 0.005)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], 0.06, r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    draw_head(d)


HEAD = HeadDef("snapmaker_u1", "SNAPMAKER_U1", draw_art, TIP, entry=ENTRY)
