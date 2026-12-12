# SPDX-License-Identifier: GPL-3.0-or-later
"""Sovol Zero and SV08 Max: a tall faceted pale blue shell, a dark trapezoid cap over a light ledge, a recessed panel
between two ridges carrying a large blower low on the face, and chamfered lower corners.

Every vertex is a pixel measured off a square-on front photo of the head (Sovol's SV08 Max extruder kit listing,
cropped so the shell spans rows 12 to 634 about column 197.5). The part is mirror-symmetric, so each feature is read on
whichever side the photo shows clearly (the knob hides the upper right, a clip the lower left) and mirrored.
"""
from ..head import Drawing, HeadDef

PHOTO_TOP, PHOTO_BOTTOM = 12, 634
BOTTOM = 0.05
SCALE = (1.0 - BOTTOM) / (PHOTO_BOTTOM - PHOTO_TOP)


def _px(half, row):
    """A photo point, given as its distance from the centre column and its row, in shell units."""
    return (half * SCALE, 1.0 - (row - PHOTO_TOP) * SCALE)


# Silhouette, right half, top to bottom: the top edge's corner, the upper chamfer's bend, the side's top and foot,
# the lower chamfer's bend, and the bottom corner.
S0, S2, S3 = _px(107, 14), _px(162, 56), _px(187.5, 112)
S4, S5, S6 = _px(182.5, 570), _px(148.5, 600), _px(105.5, 632)
# Inner corners: the cap's upper corner, just inside the upper chamfer, its lower corner, the ledge's lower corner, the ridge's foot, the panel's waist, where the
# corner facet meets the side and the lower chamfer, and the panel's foot on the bottom edge.
S1, C1, D1 = _px(137.5, 38), _px(90, 162.5), _px(47.5, 214)
L1, V = _px(170.5, 485), _px(117.5, 477.5)
P, E7, B1 = _px(184, 485), _px(134.5, 609), _px(70, 634)
# The inner edge of the narrow bevel running down each side, from the side's top to the ridge's foot.
R = _px(179, 112)

# Depth into the head: the ridges stand forward, the panel and ledge sit just behind them, the silhouette further back.
# The shell is 0.56 of its height deep, from a side photo of the same kit.
RIDGE_Y, PANEL_Y, TOP_Y, CORNER_Y, SIDE_Y, DEPTH = 0.0, 0.015, 0.02, 0.02, 0.035, 0.53

# Photo colors, read on the right half: the left half sits against the white backdrop and washes out.
CAP, LEDGE, PANEL = "#76a4d5", "#aac7e9", "#92b4e0"
INNER = "#b2cbea"  # the walls from each ridge down into the panel
OUTER = "#90b0d7"  # the ridge out to the side
BAND = "#adc2e1"  # the narrow bevel down each side
LOWER = "#a5c1e5"  # under the ridge's foot, sloping in to the panel's foot
CORNER = "#96b2d7"  # the narrow facet on the lower chamfer
FLANK, TOP = "#8fb8e4", "#9cc0e8"
TIP = (0.0, 0.03, 0.02)
FAN_Z = _px(0, 382)[1]
FAN_R = 105 * SCALE


def _pt(xz, y, side):
    return (side * xz[0], y, xz[1])


def _front(d):
    cap = [((0.0, 1.0), TOP_Y), (S0, TOP_Y), (S1, CORNER_Y), (C1, RIDGE_Y), ((0.0, C1[1]), RIDGE_Y)]
    ledge = [((0.0, C1[1]), RIDGE_Y), (C1, RIDGE_Y), (D1, PANEL_Y), ((0.0, D1[1]), PANEL_Y)]
    panel = [((0.0, D1[1]), PANEL_Y), (D1, PANEL_Y), (V, PANEL_Y), (B1, PANEL_Y), ((0.0, BOTTOM), PANEL_Y)]
    # One half, mirrored exactly about the centre line.
    for side in (-1, 1):
        def facet(points, color):
            d.scene.poly([_pt(xz, y, side) for xz, y in points], color)

        facet([(S1, CORNER_Y), (S2, SIDE_Y), (S3, SIDE_Y), (R, SIDE_Y / 2), (L1, RIDGE_Y), (C1, RIDGE_Y)], OUTER)
        facet([(S3, SIDE_Y), (P, SIDE_Y), (L1, RIDGE_Y), (R, SIDE_Y / 2)], BAND)
        facet([(C1, RIDGE_Y), (D1, PANEL_Y), (V, PANEL_Y), (L1, RIDGE_Y)], INNER)
        facet([(L1, RIDGE_Y), (P, SIDE_Y), (S4, SIDE_Y), (S5, SIDE_Y), (E7, SIDE_Y)], CORNER)
        facet([(L1, RIDGE_Y), (V, PANEL_Y), (B1, PANEL_Y), (S6, CORNER_Y), (E7, SIDE_Y)], LOWER)
        facet(cap, CAP)
        facet(ledge, LEDGE)
        facet(panel, PANEL)


def _body(d):
    """The sides and top behind the front facets, back to the rear of the shell."""
    right = [S0, S2, S3, S4, S5, S6, (S6[0], BOTTOM)]
    outline = right + [(-x, z) for x, z in reversed(right)]
    d.solid(outline, SIDE_Y, DEPTH, FLANK, amb=0.85, dif=0.25, spec=0.0)
    d.scene.poly([(-S0[0], TOP_Y, 1.0), (S0[0], TOP_Y, 1.0), (S0[0], SIDE_Y, 1.0), (-S0[0], SIDE_Y, 1.0)], TOP)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], BOTTOM + 0.03, r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    _body(d)
    _front(d)
    d.blower(0.0, FAN_Z, FAN_R, PANEL_Y - 0.002, throat="#242530", blade="#4a4b52", hub="#4a4a4d", hub_r=0.5)


HEAD = HeadDef("sovol_zero", "SOVOL_ZERO", draw_art, TIP, entry=(0.0, 0.26, 1.035))
