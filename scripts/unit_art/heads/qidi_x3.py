# SPDX-License-Identifier: GPL-3.0-or-later
"""Qidi X-Plus 3, X-Smart 3 and X-Max 3: a white front cover with a ring of six openings round the hotend fan, a
rounded-triangle dimple at each corner, a label across the top and a notch where the filament tube enters, under a
dark bracket band and over a grey foot, all on a white housing.

Every vertex is a pixel measured off a front photo of an X-Plus 3's mounted head (CleverCreations' review, photo 9,
1600 px wide, cropped at 540,120). The camera sits a little above and left of centre, so the cover's sides lean in
toward the bottom: its edges run from columns 43 and 446 at row 400 to 55 and 426 at row 720. Each point's column is
read against that row's centre and half-width and scaled to a 200 px half-width; rows are used as they stand. The cover
is mirror-symmetric, so its outline, grille, dimples and foot are read on the left half, which the cable chain leaves
clear, and mirrored. The label is not symmetric and is read as it stands.
"""
import math

from ..head import Drawing, HeadDef, rounded

TOP_ROW, BASE_ROW = 110, 817  # the housing's top and the foot's underside
PX = 1.0 / (BASE_ROW - TOP_ROW)
HALF = 200


def _edges(row):
    """The cover's left and right edge columns at a row, as the photo's perspective leans them."""
    return 43 + 0.0375 * (row - 400), 446 - 0.0625 * (row - 400)


def _col(col, row):
    """A photo pixel as a head point: its column against the row's centre, scaled to the cover's half-width."""
    left, right = _edges(row)
    return ((col - (left + right) / 2) * HALF / ((right - left) / 2) * PX, (BASE_ROW - row) * PX)


def _px(half, row):
    """A point already given as its distance from the centre line and its row."""
    return (half * PX, (BASE_ROW - row) * PX)


def mirror_half(left):
    """A symmetric outline from its left half, listed top to bottom as (half, row), half counted outward."""
    pts = [_px(-h, r) for h, r in left]
    return pts + [(-x, z) for x, z in reversed(pts) if x != 0]


# Cover, left half: the top edge, the side and the bottom chamfer to the bottom edge.
COVER = [(0, 190), (HALF, 190), (HALF, 725), (145, 770), (0, 770)]
# The notch the tube enters, as it stands: left of the centre line, over the fitting.
NOTCH_COLS, NOTCH_FOOT, NOTCH_R = (178, 285), 272, 15
FITTING_COL = 235
BAND_ROWS, BAND_HALF = (110, 190), 205
FOOT_HALF, FOOT_ROWS = 132, (770, 817)
FLAP_HALF, FLAP_ROWS = 165, (715, 750)
# The label as it stands: its left and right edge columns and its rows.
LABEL_COLS, LABEL_ROWS = (65, 445), (295, 400)
ARROW_COLS, ARROW_ROWS = (136, 179), (309, 355)
TEXT_COLS, TEXT_ROWS = (205, 420), (308, 324, 340, 356)
# The grille: six openings round a solid hub, between a circle and a wider ellipse.
GRILLE_ROW, HUB_R, OUTER_RX, OUTER_RY = 572, 55, 110, 86
OPENING_SPAN = math.radians(44)
# The dimples, left column: a top and a bottom one, each a rounded triangle with its point toward the grille.
DIMPLE_HALF, DIMPLE_ROWS = 114, (484.5, 666)
DIMPLE = [(-28, -20), (25, -12), (-8, 22)]
FITTING_ROW = 245

DEPTH, BAND_DEPTH, HOUSING_FRONT = 300, 60, 20

# Photo colors.
COVER_WHITE, HOUSING, LABEL, LABEL_EDGE, TEXT, ARROW = "#d6d7db", "#f2f2f4", "#f8f7f8", "#c4c5c9", "#a8a9ad", "#f28a70"
BAND, FOOT, FLAP, OPENING, DIMPLE_FILL, DIMPLE_EDGE, NOTCH = "#716f76", "#7e7d82", "#c9cacf", "#343232", "#c3c4c9", "#a6a7ac", "#3a3b46"

TIP = (0.0, 0.18, (BASE_ROW - 835) * PX)


def _y(px):
    return px * PX


def _rect(c0, c1, r0, r1):
    """A rectangle read off the photo as it stands."""
    return [_col(c0, r1), _col(c1, r1), _col(c1, r0), _col(c0, r0)]


def _housing(d):
    """The white housing the cover clips onto, and the dark bracket band above the cover."""
    outline = mirror_half([(0, TOP_ROW), (HALF, TOP_ROW), (HALF, 725), (FOOT_HALF + 10, 770), (0, 770)])
    d.solid(outline, _y(HOUSING_FRONT), _y(DEPTH), HOUSING, amb=0.85, dif=0.25, spec=0.0)
    band = mirror_half([(0, BAND_ROWS[0]), (BAND_HALF, BAND_ROWS[0]), (BAND_HALF, BAND_ROWS[1]), (0, BAND_ROWS[1])])
    d.solid(band, _y(4), _y(BAND_DEPTH), BAND, amb=0.8, dif=0.3, spec=0.05)
    foot = mirror_half([(0, FOOT_ROWS[0]), (FOOT_HALF, FOOT_ROWS[0]), (FOOT_HALF, FOOT_ROWS[1]), (0, FOOT_ROWS[1])])
    d.solid(foot, _y(10), _y(DEPTH - 40), FOOT, amb=0.8, dif=0.3, spec=0.05)


def _cover(d):
    cover = mirror_half(COVER)
    (nl, top), (nr, _) = _col(NOTCH_COLS[0], 190), _col(NOTCH_COLS[1], 190)
    foot = _px(0, NOTCH_FOOT)[1]
    # The cover's top edge runs left to right with the notch cut down into it.
    i = cover.index(_px(0, 190))
    notch = [(nl, top), (nl, foot), (nr, foot), (nr, top)]
    if d.detail:
        notch = [notch[0]] + rounded(notch, NOTCH_R * PX)[1:-1] + [notch[-1]]
    outline = cover[:i] + notch + cover[i + 1:]
    d.solid(outline, 0.0, _y(DEPTH - 10), COVER_WHITE, amb=0.85, dif=0.25, spec=0.0)
    d.scene.poly([(x, -0.0005, z) for x, z in outline], COVER_WHITE)
    # The housing's dark top shows through the notch, round the tube's fitting.
    d.scene.poly([(x, _y(HOUSING_FRONT) - 0.001, z) for x, z in [(nl, top), (nr, top), (nr, foot), (nl, foot)]], NOTCH)
    d.collet(_col(FITTING_COL, FITTING_ROW)[0], _y(HOUSING_FRONT + 25), _px(0, FITTING_ROW)[1] - 0.035, color="#1e1e22")
    flap = mirror_half([(0, FLAP_ROWS[0]), (FLAP_HALF, FLAP_ROWS[0]), (FLAP_HALF, FLAP_ROWS[1]), (0, FLAP_ROWS[1])])
    d.scene.poly([(x, -0.001, z) for x, z in flap], FLAP)


def _label(d):
    d.scene.poly([(x, -0.001, z) for x, z in _rect(*LABEL_COLS, *LABEL_ROWS)], LABEL_EDGE)
    inset = [(x, -0.0015, z) for x, z in _rect(LABEL_COLS[0] + 3, LABEL_COLS[1] - 3, LABEL_ROWS[0] + 3, LABEL_ROWS[1] - 3)]
    d.scene.poly(inset, LABEL)
    if d.detail:
        d.scene.poly([(x, -0.002, z) for x, z in _rect(*ARROW_COLS, *ARROW_ROWS)], ARROW)
        for row in TEXT_ROWS:
            d.scene.poly([(x, -0.002, z) for x, z in _rect(TEXT_COLS[0], TEXT_COLS[1], row, row + 7)], TEXT)


def _ellipse_point(t, rx, ry, cz):
    return (rx * PX * math.cos(t), cz + ry * PX * math.sin(t))


def _grille(d):
    cz = _px(0, GRILLE_ROW)[1]
    for i in range(6):
        mid = math.radians(90 + 60 * i)
        steps = 6 if d.detail else 3
        ts = [mid - OPENING_SPAN / 2 + OPENING_SPAN * k / steps for k in range(steps + 1)]
        outer = [_ellipse_point(t, OUTER_RX, OUTER_RY, cz) for t in ts]
        inner = [_ellipse_point(t, HUB_R, HUB_R, cz) for t in reversed(ts)]
        d.scene.poly([(x, -0.001, z) for x, z in outer + inner], OPENING)


def _dimples(d):
    if not d.detail:
        return
    for row, flip in zip(DIMPLE_ROWS, (1, -1)):
        for side in (-1, 1):
            pts = [(side * (DIMPLE_HALF + dx) * PX, (BASE_ROW - (row + flip * dr)) * PX) for dx, dr in DIMPLE]
            pts = rounded(pts, 6 * PX)
            d.scene.poly([(x, -0.001, z) for x, z in pts], DIMPLE_EDGE)
            inner = [(x * 0.97 + side * DIMPLE_HALF * PX * 0.03, z) for x, z in pts]
            d.scene.poly([(x, -0.0015, z) for x, z in inner], DIMPLE_FILL)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], 0.0, r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    _housing(d)
    _cover(d)
    _label(d)
    _grille(d)
    _dimples(d)


HEAD = HeadDef("qidi_x3", "QIDI_X3", draw_art, TIP, entry=(_col(FITTING_COL, FITTING_ROW)[0], _y(HOUSING_FRONT + 25), _px(0, FITTING_ROW)[1]), size=1.29)
