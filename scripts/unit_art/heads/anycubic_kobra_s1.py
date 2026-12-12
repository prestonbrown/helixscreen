# SPDX-License-Identifier: GPL-3.0-or-later
"""Anycubic Kobra S1: a tall silver cover, rounded hard at the top, with a large blower in its upper half and the
ANYCUBIC wordmark below it, over an orange lip and a tapering orange foot split by the nozzle's dark shroud.

Every dimension is a pixel measured off a square-on front photo of the head (Tom's Hardware's Kobra S1 review),
cropped so the head spans rows 27 (cover top) to 452 (foot bottom) about column 164.
"""
import math

from ..head import Drawing, HeadDef, lofted_cover, wordmark

PHOTO_TOP, PHOTO_BOTTOM = 27, 452
BOTTOM, TOP = 0.05, 1.0
SCALE = (TOP - BOTTOM) / (PHOTO_BOTTOM - PHOTO_TOP)


def _len(px):
    return px * SCALE


def _z(row):
    return TOP - (row - PHOTO_TOP) * SCALE


# The face takes the photo's silver; the loft behind it, darker, turns the flanks and top away from the light.
SILVER, SILVER_LOFT, LIP, FOOT, FOOT_SHADOW, SHROUD = "#eceee9", "#cfd2ce", "#f28a5e", "#d06b52", "#95442e", "#2e2a28"
BEZEL, THROAT, BLADE, HUB, LETTERS = "#9a9c99", "#4e4f52", "#c4c6c3", "#c9cec9", "#b3b6b2"
HALF = _len(121)
TOP_RADIUS = _len(58)  # the cover's top corners, seen head on
EDGE_RADIUS = 0.05  # the cover's vertical edges rolling back into its flanks
COVER_BOTTOM, LIP_BOTTOM = _z(352), _z(392)
LIP_TOP_HALF, LIP_BOTTOM_HALF = _len(120), _len(100)
NOTCH_TOP, NOTCH_HALF = _z(420), _len(42.5)
# A leg's outer edge, top to bottom: a gentle taper, then a rounded bottom corner. (half width, row) pairs.
LEG_EDGE = [(_len(h), _z(row)) for h, row in ((108, 388), (91.5, 432), (86.5, 436), (77.5, 440), (70, 446), (62.5, 452))]
SHROUD_HALF, SHROUD_BOTTOM = _len(30), _z(455)
FAN_Z, BEZEL_R, FAN_R, HUB_R = _z(174), _len(69), _len(63), 30 / 63
WORD_Z, WORD_H, WORD_W = _z(312), _len(17), _len(143)
DEPTH = 0.42
# Depth into the head of the foot's face, the shroud's face and the notch's back wall.
FOOT_FRONT, SHROUD_FRONT, NOTCH_BACK = 0.012, 0.03, 0.08
TIP = (0.0, 0.1, 0.0)


def _cover_half(z):
    """Straight sides rounding into the top through TOP_RADIUS."""
    rise = z - (TOP - TOP_RADIUS)
    if rise <= 0:
        return HALF
    return HALF - TOP_RADIUS + math.sqrt(max(0.0, TOP_RADIUS**2 - rise**2))


def _lip_half(z):
    """The lip narrows along a quarter circle from the cover's width to its rounded bottom."""
    t = (COVER_BOTTOM - z) / (COVER_BOTTOM - LIP_BOTTOM)
    return LIP_BOTTOM_HALF + (LIP_TOP_HALF - LIP_BOTTOM_HALF) * math.sqrt(max(0.0, 1 - t * t))


def _flat(z):
    return 0.0


def _foot(d):
    """Two legs tapering to the bottom, joined above the notch the shroud hangs in; one half mirrored about the centre.

    Back to front: the foot's body behind the notch, the notch's shadowed back wall, the shroud, then the legs' front,
    so each part covers only what stands behind it."""
    right = LEG_EDGE[::-1]
    body = [(-x, z) for x, z in reversed(right)] + right
    d.solid(body, NOTCH_BACK, DEPTH, FOOT, amb=0.95, dif=0.2, spec=0.0)
    d.face([(-NOTCH_HALF, BOTTOM), (NOTCH_HALF, BOTTOM), (NOTCH_HALF, NOTCH_TOP), (-NOTCH_HALF, NOTCH_TOP)], NOTCH_BACK - 0.001, FOOT_SHADOW, amb=1.0, dif=0.0, spec=0.0)
    d.solid([(-SHROUD_HALF, SHROUD_BOTTOM), (SHROUD_HALF, SHROUD_BOTTOM), (SHROUD_HALF, NOTCH_TOP), (-SHROUD_HALF, NOTCH_TOP)], SHROUD_FRONT, NOTCH_BACK, SHROUD, amb=0.9, dif=0.3, spec=0.1)
    right = [(NOTCH_HALF, NOTCH_TOP), (NOTCH_HALF, BOTTOM)] + LEG_EDGE[::-1]
    legs = [(-x, z) for x, z in reversed(right)] + right
    d.solid(legs, FOOT_FRONT, NOTCH_BACK, FOOT, amb=0.95, dif=0.2, spec=0.0)


def _front_face(d, half, z0, z1, corner, color, steps):
    """The flat front of a lofted part painted whole, so the loft's centre seam does not show."""
    zs = [z0 + (z1 - z0) * i / steps for i in range(steps + 1)]
    right = [(half(z) - corner, z) for z in zs]
    d.face(right + [(-x, z) for x, z in reversed(right)], 0.0, color)


def _wordmark(d):
    """ANYCUBIC with the I set narrow, as the badge spaces it."""
    w = WORD_W / (7 + 0.4 + 7 * 0.35)
    advances = [(c, (0.4 if c == "I" else 1.0) * w) for c in "ANYCUBIC"]
    x = -WORD_W / 2
    for c, a in advances:
        wordmark(d, c, x + a / 2, WORD_Z, w, WORD_H, 0.0, LETTERS, 0.006)
        x += a + w * 0.35


def _fan(d):
    d.disc(0.0, FAN_Z, BEZEL_R, -0.001, BEZEL, amb=0.9, dif=0.2, spec=0.0)
    d.blower(0.0, FAN_Z, FAN_R, -0.002, throat=THROAT, blade=BLADE, hub=HUB, hub_r=HUB_R)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], SHROUD_BOTTOM + 0.01, r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    _foot(d)
    lofted_cover(d, _flat, _lip_half, 0.035, LIP_BOTTOM, COVER_BOTTOM, DEPTH, LIP, stations=6)
    # Lofted only where the outline changes: a flat run of stations shows its seams.
    lofted_cover(d, _flat, _cover_half, EDGE_RADIUS, COVER_BOTTOM, TOP - TOP_RADIUS, DEPTH, SILVER_LOFT, stations=1)
    lofted_cover(d, _flat, _cover_half, EDGE_RADIUS, TOP - TOP_RADIUS, TOP, DEPTH, SILVER_LOFT, stations=12)
    _front_face(d, _lip_half, LIP_BOTTOM, COVER_BOTTOM, 0.035, LIP, 6)
    _front_face(d, _cover_half, COVER_BOTTOM, TOP, EDGE_RADIUS, SILVER, 24)
    _fan(d)
    if d.detail:
        _wordmark(d)


HEAD = HeadDef("anycubic_kobra_s1", "ANYCUBIC_KOBRA_S1", draw_art, TIP, entry=(0.0, 0.21, TOP + 0.035))
