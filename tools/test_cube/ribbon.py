# SPDX-License-Identifier: GPL-3.0-or-later
"""The HelixScreen ribbon as printable outlines, from points read off the logo.

Units of the points are logo pixels; the results are mm, centered on 0,0.
"""

import numpy as np
from scipy.interpolate import splev, splprep
from shapely.affinity import rotate, scale, translate
from shapely.geometry import LineString, Polygon
from shapely.ops import unary_union

CENTER = (545, 415)
LOGO_WIDTH = 998


def spline(points, count=120, smooth=0):
    knots, _ = splprep(np.array(points, float).T, s=smooth, k=3)
    return np.array(splev(np.linspace(0, 1, count), knots)).T


def tapered(line, half_widths):
    """A strip along `line`, half_widths on each side of it."""
    step = np.gradient(line, axis=0)
    normal = np.c_[-step[:, 1], step[:, 0]] / np.linalg.norm(step, axis=1)[:, None]
    offset = normal * half_widths[:, None]
    return Polygon(np.vstack([line + offset, (line - offset)[::-1]])).buffer(0)


def build(width, slits, slit, fold, taper=True):
    """The ribbon `width` mm long, cut by `slits` lengthwise slits `slit` mm wide and a
    crease `fold` mm wide at each end. With taper the slits and creases run out to a point;
    without it they keep one width, for a nozzle that cannot draw a point.

    Returns the whole ribbon ("all") and its three colors.
    """
    k = width / LOGO_WIDTH

    def other_half(shape):
        return rotate(shape, 180, origin=CENTER)

    top = spline([(125, 120), (165, 58), (222, 18), (290, 3), (390, 14), (500, 45), (620, 90),
                  (750, 152), (870, 235), (960, 325), (1018, 395), (1042, 465), (1030, 535)], 200, 20)
    edge = np.vstack([top, [(1030, 535), (965, 710)]])
    outline = Polygon(np.vstack([edge[:-1], (2 * np.array(CENTER) - edge)[:-1]])).buffer(0)
    inner = spline([(135, 265), (185, 254), (260, 250), (370, 260), (500, 293), (610, 338),
                    (700, 385), (800, 455), (880, 525), (955, 565)], 160, 10)
    hole = Polygon(np.vstack([inner, 2 * np.array(CENTER) - inner])).buffer(0)
    if hole.geom_type != "Polygon":
        hole = max(hole.geoms, key=lambda g: g.area)
    hole = hole.buffer(-6).buffer(6)

    upper = spline([(318, 6), (390, 14), (500, 45), (620, 90), (750, 152), (870, 235), (985, 350)])
    lower = spline([(250, 250), (370, 260), (500, 293), (610, 338), (700, 385), (800, 455), (925, 560)])
    crease = spline([(152, 268), (134, 240), (126, 205), (125, 165)], 40)
    cuts = []
    for i in range(1, slits + 1):
        share = i / (slits + 1)
        line = (1 - share) * upper + share * lower
        if taper:
            half = slit / k / 2 * np.clip(np.sin(np.pi * np.linspace(0, 1, len(line))) * 2.6, 0, 1) ** 0.8
            cuts.append(tapered(line, np.maximum(half, 0.2)))
        else:
            cuts.append(LineString(line[8:-11]).buffer(slit / k / 2))
    if taper:
        cuts.append(tapered(crease, np.linspace(fold / k / 2, 0.4, 40)))
    else:
        cuts.append(LineString([(250, 300), *crease[:12]]).buffer(fold / k / 2))
    cuts += [other_half(c) for c in cuts]

    ribbon = outline.difference(hole).difference(unary_union(cuts))
    parts = ribbon.geoms if ribbon.geom_type != "Polygon" else [ribbon]
    ribbon = unary_union([g for g in parts if g.area * k * k > 0.3])
    ribbon = ribbon.buffer(0.1 / k).buffer(-0.2 / k).buffer(0.1 / k)

    # Blue on the left; right of the change the upper strands are orange, the lower ones red.
    right = Polygon([(660, -50), (1300, -50), (1300, 900), (400, 900), (430, 880)])
    above = Polygon([(300, -100), (1300, -100), (1300, 760), (966, 760), (966, 706), (965, 665),
                     (964, 625), (956, 590), (938, 562), (545, 415)])
    colored = ribbon.intersection(right)

    def mm(shape):
        moved = translate(shape, -CENTER[0], -CENTER[1])
        return scale(moved, k, -k, origin=(0, 0)).simplify(0.008)

    return {"all": mm(ribbon), "blue": mm(ribbon.difference(right)),
            "orange": mm(colored.intersection(above)), "red": mm(colored.difference(above))}
