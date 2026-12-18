# SPDX-License-Identifier: GPL-3.0-or-later
"""Snapmaker U1: a deep black head with a white shroud over its front.

Seen from the side the shroud is an upside-down L: a white top that runs back over the black core,
and a full-height column at the front. A low white band closes the L's foot under the core. The top
rolls over into the front and both sides; the front face is framed by a chamfer up both upright
edges, and its bottom edge rolls under. On the face: the Snapmaker logo, a clean round opening with
the yellow fan down a white bore, and a seam across the bottom cap. A small rectangular mark
sits on the top just behind the front edge.

Behind the white, the black body stands as tall as the white top, its top and back edges rounded.
Its deck carries the orange release paddle lying in a slot at its left edge, four screw holes,
the filament tube's collar with a curved slot beside it, and the cable clip across its back.
"""
import dataclasses
import math

from .. import kit
from ..head import Drawing, HeadDef, circle

WHITE, TRIM, BODY, HOLE, ORANGE = "#ececea", "#b9b9b6", "#2b2c30", "#0f1012", "#e0772c"
BORE = "#dcdcd8"
FAN_RING, FAN_BLADE, FAN_HUB, FAN_MARK = "#1c1d20", "#4a4b50", "#d8aa2c", "#b98f1f"
LABEL, GRILLE = "#c7c8ca", "#18191b"
# The head as measured off the photos: the white is 0.59 as wide as it is tall and the head about
# as deep as it is tall. The white top runs back 0.55 of the depth; the column at the front is 0.62 of that, full height. The band of white over the core
# reaches 0.26 of the height down the side, and a low white band closes the foot under the core.
HALF_WIDTH, DEPTH, BOTTOM, TOP = 0.28, 1.0, 0.05, 1.0
SHROUD_DEPTH = 0.55
COLUMN_DEPTH = 0.34
BAND_Z = 0.75
FOOT_Z = BOTTOM + 0.07
L_CORNER = 0.05  # the rounded inside corner of the L, where the band meets the column
CORE_INSET = 0.012
# Edges: the top rolls over into the front and both sides over 0.08 of the height (the roundover's
# band against the front's height in 0addcaac and 547c744d, and its profile in 51f0990a); the
# upright front edges are chamfered 0.08 of the width, top to bottom; the bottom edge rolls under
# over 0.1 of the height.
ROUND = 0.075
CHAMFER = 0.045
UNDER = 0.09
# The black body: its bottom 0.17 of the height above the white's, its top edges and upright back
# edges rounded.
BODY_BOTTOM = 0.21
BODY_ROUND = 0.06
# On the front, measured up the face from its bottom in widths W: the seam 0.37 W, the opening's
# centre 0.77 W and its radius 0.31 W, the logo's x-height centre 1.36 W and the logo 0.59 W wide.
SEAM_Z = 0.26
FAN_Z, OPENING_R = 0.48, 0.176
# The fan sits 0.055 down a white bore that slopes in from the rim to the fan's blade ring, 0.91
# of the opening across. Seen head on the sloping wall shows 0.09 of the radius all round; tilted,
# it shows most on the side away from the camera (547c744d: 55 px of a 217 px radius at the
# bottom; 0addcaac: about 0.3 of the radius on the side away from the camera). The hub is 0.76 of
# the ring and sits back in the impeller, so the blades show most below it.
BORE_DEPTH, FAN_R, HUB_R, HUB_SINK, RIM_SHADOW = 0.055, 0.16, 0.12, 0.02, 0.03
LOGO_Z, LOGO_X_HEIGHT, LOGO_GAP = 0.81, 0.0375, 0.0035
MARK = (0.0, 0.155, 0.065, 0.026)  # the top's small mark: centre x, centre y, width, depth
# On the deck.
# The release paddle's slot: a square opening through the deck's left edge, between the front and
# back pairs of screw holes (x0, x1, y0, y1).
SLOT = (-HALF_WIDTH, -0.09, 0.67, 0.83)
# The paddle: a curved orange wedge lying in the slot's outer end, its inner end just proud of the
# deck at x -0.19, rolling over the deck's left edge 0.015 past the wall and down the side to a
# 0.02 tip 0.09 below the deck; 0.14 long front to back.
PADDLE_X, PADDLE_OVER, PADDLE_DROP, PADDLE_T, PADDLE_INSET = -0.19, 0.015, 0.09, 0.02, 0.01
SCREWS = [(-0.145, 0.6), (0.145, 0.6), (-0.145, 0.88), (0.145, 0.88)]
COLLAR = (0.03, 0.75)
CLIP = (0.03, 0.9, 0.11)  # centre x, centre y, half length of the dog-bone bar across the back
# The nozzle shows through under the white block, centred, behind its front edge.
TIP = (0.0, 0.25, 0.02)
ENTRY = (COLLAR[0], COLLAR[1], TOP + 0.045)
CABLE_TOP = (CLIP[0] - CLIP[2], CLIP[1], TOP + 0.06)
WHITE_LIGHT = {"amb": 0.82, "dif": 0.4}


def _round_in(z, top, r):
    """How far a roundover of radius r at the top edge pulls the surface in at height z."""
    over = z - (top - r)
    return r - math.sqrt(max(0.0, r * r - over * over)) if over > 0 else 0.0


def _under_in(z):
    """How far the front's rolled bottom edge pulls the face back at height z."""
    under = BOTTOM + UNDER - z
    return UNDER - math.sqrt(max(0.0, UNDER * UNDER - under * under)) if under > 0 else 0.0


def _arc_zs(z0, z1, steps):
    """Heights from z0 to z1 bunched toward z1, so a roundover there gets even facets."""
    return [z0 + (z1 - z0) * math.sin(math.pi / 2 * i / steps) for i in range(steps + 1)]


def _poly(d, pts, color, **shade):
    """A shaded facet."""
    a, b = pts[0], pts[1]
    u = tuple(q - p for p, q in zip(a, b))
    n = (0.0, 0.0, 0.0)
    for c in pts[2:]:
        v = tuple(q - p for p, q in zip(a, c))
        n = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0])
        if kit.dot(n, n) > 1e-14:
            break
    n = kit.norm(n)
    if kit.dot(n, d.camera.view) < 0:
        n = tuple(-x for x in n)
    lit = kit.shade(d.camera, color, n, **{"amb": 0.62, "dif": 0.55, "spec": 0.18, **shade})
    d.scene.poly(pts, lit)
    return lit


def _hull(points):
    """The convex hull of screen points (monotone chain)."""
    pts = sorted(set(points))
    if len(pts) < 3:
        return pts

    def half(seq):
        out = []
        for p in seq:
            while len(out) >= 2 and (out[-1][0] - out[-2][0]) * (p[1] - out[-2][1]) - (out[-1][1] - out[-2][1]) * (p[0] - out[-2][0]) <= 0:
                out.pop()
            out.append(p)
        return out[:-1]

    return half(pts) + half(reversed(pts))


def _loft(d, sections, color, skip_front=False, skip_back=False, **shade):
    """A convex solid from horizontal sections, each (z, outline) with the outline counter-clockwise
    seen from above and the same point count in every section: its camera-facing side facets, then
    its top. The facets sit on their silhouette filled in their own colour, so the hairline seams
    between neighbouring facets never show the background through."""
    underlay = len(d.scene.items)
    for (za, a), (zb, b) in zip(sections, sections[1:]):
        n = len(a)
        for i in range(n):
            j = (i + 1) % n
            quad = [(a[i][0], a[i][1], za), (a[j][0], a[j][1], za), (b[j][0], b[j][1], zb), (b[i][0], b[i][1], zb)]
            ex, ey = a[j][0] - a[i][0], a[j][1] - a[i][1]
            if ex * ex + ey * ey < 1e-12:
                ex, ey = b[j][0] - b[i][0], b[j][1] - b[i][1]
            if ex * ex + ey * ey < 1e-12:
                continue
            up = kit.norm((b[i][0] - a[i][0], b[i][1] - a[i][1], zb - za))
            out = kit.norm((ey * up[2], -ex * up[2], ex * up[1] - ey * up[0]))
            if skip_front and out[1] < -0.9:
                continue
            if skip_back and out[1] > 0.9:
                continue
            if kit.dot(out, d.camera.view) > 0:
                _poly(d, quad, color, **shade)
    z, top = sections[-1]
    if d.camera.view[2] > 0:
        _poly(d, [(x, y, z) for x, y in top], color, **shade)
    drawn = d.scene.items[underlay:]
    if drawn:
        silhouette = _hull([p for item in drawn for p in item.points])
        d.scene.items.insert(underlay, dataclasses.replace(drawn[len(drawn) // 2], points=silhouette))


def _plan(x0, x1, y0, y1, front, back, steps=4):
    """A plan outline from (x0, y0) to (x1, y1), counter-clockwise seen from above: its front
    corners cut by front (a chamfer), its back corners rounded by back."""
    pts = [(x0 + front, y0), (x1 - front, y0), (x1, y0 + front)]
    for i in range(steps + 1):
        a = math.pi / 2 * i / steps
        pts.append((x1 - back + back * math.cos(a), y1 - back + back * math.sin(a)))
    for i in range(steps + 1):
        a = math.pi / 2 + math.pi / 2 * i / steps
        pts.append((x0 + back + back * math.cos(a), y1 - back + back * math.sin(a)))
    pts.append((x0, y0 + front))
    return pts


def _column_sections(steps):
    """The white column: the front leaning back into the top's roundover and rolling under at the
    bottom, the sides pulled in by the top's roundover, chamfered front corners all the way up."""
    zs = _arc_zs(BOTTOM + UNDER, BOTTOM, steps)[::-1] + _arc_zs(TOP - ROUND, TOP, steps)
    out = []
    for z in zs:
        lean = max(_round_in(z, TOP, ROUND), _under_in(z))
        w = HALF_WIDTH - _round_in(z, TOP, ROUND)
        c = min(CHAMFER, max(0.0, COLUMN_DEPTH - lean - 1e-3))
        out.append((z, _plan(-w, w, lean, COLUMN_DEPTH, c, 0.0, steps=1)))
    return out


def _band_sections(y0, y1, z0, steps, half_width=HALF_WIDTH, r=ROUND):
    """A section from y0 back to y1, flat on top and rolled over into both sides by r, from z0 up."""
    out = []
    for z in [z0] + _arc_zs(TOP - r, TOP, steps):
        w = half_width - _round_in(z, TOP, r)
        out.append((z, [(-w, y0), (w, y0), (w, y1), (-w, y1)]))
    return out


def _body(d):
    """The black body behind the white, as tall as the white top, its top and back edges rounded."""
    steps = 6 if d.detail else 3
    sections = []
    for z in [BODY_BOTTOM] + _arc_zs(TOP - BODY_ROUND, TOP, steps):
        inset = _round_in(z, TOP, BODY_ROUND)
        w = HALF_WIDTH - inset
        sections.append((z, _plan(-w, w, SHROUD_DEPTH, DEPTH - inset, 0.0, max(0.005, BODY_ROUND * 0.8 - inset), steps=3)))
    _loft(d, sections, BODY, skip_front=True)
    # The white plate under its middle.
    _loft(d, [(BODY_BOTTOM - 0.045, _plan(-0.13, 0.13, 0.74, 0.84, 0.0, 0.01, 2)), (BODY_BOTTOM, _plan(-0.13, 0.13, 0.74, 0.84, 0.0, 0.01, 2))],
          WHITE, **WHITE_LIGHT)
    if d.detail:
        _body_side(d)


def _side_rect(d, y0, y1, z0, z1, color, x=None, **shade):
    """A flat patch on the body's right side."""
    x = HALF_WIDTH + 0.001 if x is None else x
    if d.camera.view[0] > 0:
        _poly(d, [(x, y0, z0), (x, y1, z0), (x, y1, z1), (x, y0, z1)], color, **shade)


def _body_side(d):
    """The body's right side: the label patch, the window with the orange part in it, the vent grille."""
    _side_rect(d, 0.58, 0.79, 0.67, 0.8, LABEL, amb=0.8, dif=0.3)
    _side_rect(d, 0.68, 0.9, 0.47, 0.64, HOLE, amb=0.9, dif=0.2, spec=0.0)
    _side_rect(d, 0.74, 0.84, 0.5, 0.6, ORANGE, x=HALF_WIDTH + 0.0015, amb=0.7, dif=0.3)
    _side_rect(d, 0.67, 0.93, 0.25, 0.45, GRILLE, amb=0.9, dif=0.2, spec=0.0)
    x = HALF_WIDTH + 0.002
    for row in range(5):
        for col in range(6):
            y, z = 0.69 + 0.04 * col + 0.02 * (row % 2), 0.27 + 0.04 * row
            if y < 0.92:
                d.scene.poly([(x, y + dy, z + dz) for dy, dz in circle(0.0, 0.0, 0.011, 6)], "#3a3b40")


def _core(d):
    """The black core: inside the L on each side, under the band and behind the column, above the
    white foot. Its top front corner follows the L's rounded inside corner."""
    w = HALF_WIDTH - CORE_INSET
    sections = [(FOOT_Z, [(-w, COLUMN_DEPTH - 0.01), (w, COLUMN_DEPTH - 0.01), (w, SHROUD_DEPTH), (-w, SHROUD_DEPTH)]),
                (BAND_Z, [(-w, COLUMN_DEPTH - 0.01), (w, COLUMN_DEPTH - 0.01), (w, SHROUD_DEPTH), (-w, SHROUD_DEPTH)])]
    _loft(d, sections, BODY, skip_front=True)


def _foot(d):
    """The low white band under the core, closing the L's foot back to the body."""
    _loft(d, [(BOTTOM, [(-HALF_WIDTH, COLUMN_DEPTH), (HALF_WIDTH, COLUMN_DEPTH), (HALF_WIDTH, SHROUD_DEPTH), (-HALF_WIDTH, SHROUD_DEPTH)]),
              (FOOT_Z, [(-HALF_WIDTH, COLUMN_DEPTH), (HALF_WIDTH, COLUMN_DEPTH), (HALF_WIDTH, SHROUD_DEPTH), (-HALF_WIDTH, SHROUD_DEPTH)])],
          WHITE, skip_front=True, **WHITE_LIGHT)


def _l_corner(d):
    """The rounded inside corner of the L on the right side, where the band meets the column."""
    if d.camera.view[0] <= 0:
        return
    x = HALF_WIDTH + 0.0005
    cy, cz = COLUMN_DEPTH + L_CORNER, BAND_Z - L_CORNER
    arc = [(cy - L_CORNER * math.cos(a), cz + L_CORNER * math.sin(a)) for a in (math.pi / 2 * i / 6 for i in range(7))]
    _poly(d, [(x, COLUMN_DEPTH, BAND_Z)] + [(x, y, z) for y, z in arc], WHITE, **WHITE_LIGHT)


def _seam(d):
    """The seam round the bottom cap: across the front, both chamfers and both sides, each stretch
    drawn where it faces the camera."""
    w, c, k = HALF_WIDTH + 0.001, CHAMFER, math.sqrt(0.5)
    pts = [(-w, COLUMN_DEPTH), (-w, c), (-w + c, -0.001), (w - c, -0.001), (w, c), (w, COLUMN_DEPTH)]
    normals = [(-1.0, 0.0), (-k, -k), (0.0, -1.0), (k, -k), (1.0, 0.0)]
    for (a, b), (nx, ny) in zip(zip(pts, pts[1:]), normals):
        if nx * d.camera.view[0] + ny * d.camera.view[1] > 0.02:
            d.scene.line([(a[0], a[1], SEAM_Z), (b[0], b[1], SEAM_Z)], TRIM, 0.006)


def _mark(d):
    """The small rectangular mark on the top, centred just behind the front edge."""
    x, y, w, dp = MARK
    z = TOP + 0.001
    d.scene.poly([(x - w / 2, y - dp / 2, z), (x + w / 2, y - dp / 2, z), (x + w / 2, y + dp / 2, z), (x - w / 2, y + dp / 2, z)],
                 "#d6d6d2", stroke=TRIM, sw=0.004)


def _lever(d):
    """The orange release paddle: a curved plate lying in the slot, its inner end just proud of the
    deck and tilted up a little, its outer end rolled over the deck's left edge and down the side."""
    outer_x = -HALF_WIDTH - PADDLE_OVER
    r = 0.055  # the roll over the edge, centred inside the body's rounded corner
    cx, cz = outer_x + r, TOP + 0.012 - r
    top = [(PADDLE_X, TOP + 0.02), (cx, TOP + 0.012)]
    top += [(cx - r * math.sin(a), cz + r * math.cos(a)) for a in (math.pi / 2 * i / 6 for i in range(1, 7))]
    top.append((outer_x, TOP - PADDLE_DROP))
    # Its underside sweeps from the thin tip up to the deck's edge; inward of that its thick root
    # is down in the slot, hidden by the slot's front wall.
    flat = -HALF_WIDTH + BODY_ROUND
    under = [(outer_x + PADDLE_T, TOP - PADDLE_DROP + 0.005), (outer_x + 0.035, TOP - 0.055), (flat - 0.015, TOP - 0.012),
             (flat, TOP - 0.002), (PADDLE_X, TOP - 0.002)]
    y0, y1 = SLOT[2] + PADDLE_INSET, SLOT[3] - PADDLE_INSET
    d.solid(top + under, y0, y1, ORANGE, amb=0.7, dif=0.45)


def _deck(d):
    """Everything on the black deck, the flat top of the body behind the white."""
    z = TOP + 0.001
    x0, x1, y0, y1 = SLOT
    x0 = PADDLE_X  # the open part; the paddle fills the rest
    d.scene.poly([(x0, y0, z), (x1, y0, z), (x1, y1, z), (x0, y1, z)], HOLE)
    if d.detail:
        for x, y in SCREWS:
            d.scene.poly([(x + px, y + py, z) for px, py in circle(0.0, 0.0, 0.024, 12)], HOLE)
        # The curved slot beside the collar, on its left.
        cx, cy = COLLAR
        arc = [(cx + 0.085 * math.cos(a), cy + 0.085 * math.sin(a)) for a in (math.radians(140 + 80 * i / 6) for i in range(7))]
        d.scene.line([(x, y, z) for x, y in arc], HOLE, 0.014)
    # Seen from the front the paddle goes in before the white, which hides its drop down the side.
    parts = [_clip_bar, _collar] if d.camera.view[1] < 0 else [_lever, _collar, _clip_bar]
    for part in parts:
        part(d)


def _collar(d):
    """The filament tube's collar, centred across the deck."""
    cx, cy = COLLAR
    d.tube(cx, cy, TOP, ENTRY[2], 0.055, "#303135")
    d.scene.poly([(cx + px, cy + py, ENTRY[2] + 0.001) for px, py in circle(0.0, 0.0, 0.03, 12)], "#a9adb2")


def _clip_bar(d):
    """The cable clip: a dog-bone bar across the back of the deck with a hole at each end."""
    bx, by, half = CLIP
    bar = _plan(bx - half - 0.035, bx + half + 0.035, by - 0.035, by + 0.035, 0.0, 0.034, 3)
    _loft(d, [(TOP, bar), (CABLE_TOP[2], bar)], "#232428")
    for hx in (bx - half, bx + half):
        d.scene.poly([(hx + px, by + py, CABLE_TOP[2] + 0.001) for px, py in circle(0.0, 0.0, 0.018, 10)], HOLE)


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


def _bore(d):
    """The opening's white bore, sloping in from the rim to the fan: each strip of its inner wall
    shaded by where it faces, the near ones hidden behind the rim."""
    n = 48
    for i in range(n):
        a0, a1 = 2 * math.pi * i / n, 2 * math.pi * (i + 1) / n
        mid = (a0 + a1) / 2
        # The inward normal of a cone narrowing from OPENING_R at the face to FAN_R at the fan.
        inward = kit.norm((-math.cos(mid) * BORE_DEPTH, -(OPENING_R - FAN_R), -math.sin(mid) * BORE_DEPTH))
        if kit.dot(inward, d.camera.view) <= 0:
            continue
        quad = [(OPENING_R * math.cos(a0), 0.0, FAN_Z + OPENING_R * math.sin(a0)),
                (OPENING_R * math.cos(a1), 0.0, FAN_Z + OPENING_R * math.sin(a1)),
                (FAN_R * math.cos(a1), BORE_DEPTH, FAN_Z + FAN_R * math.sin(a1)),
                (FAN_R * math.cos(a0), BORE_DEPTH, FAN_Z + FAN_R * math.sin(a0))]
        d.scene.poly(quad, kit.shade(d.camera, BORE, inward, amb=0.66, dif=0.45, spec=0.05))


def _fan_parts(d):
    """The bore, then the fan down it: the dark blade ring and the yellow hub."""
    _bore(d)
    y = BORE_DEPTH
    d.disc(0.0, FAN_Z, FAN_R, y, FAN_RING, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for i in range(28):
            t = 2 * math.pi * i / 28
            edge = [(r, t + 0.25 * (r - HUB_R) / (FAN_R - HUB_R)) for r in (HUB_R * 0.95, (HUB_R + FAN_R) / 2, FAN_R * 0.98)]
            side = edge + [(r, a + 0.045) for r, a in reversed(edge)]
            d.scene.poly([(r * math.cos(a), y - 0.001, FAN_Z + r * math.sin(a)) for r, a in side], FAN_BLADE)
    hub = y + HUB_SINK
    d.disc(0.0, FAN_Z, HUB_R, hub, FAN_HUB, amb=0.75, dif=0.35, spec=0.05)
    if d.detail:
        d.disc(0.0, FAN_Z, 0.008, hub - 0.001, FAN_MARK, sides=10, amb=0.8, dif=0.3)
        d.face([(-0.006, FAN_Z + 0.075), (0.006, FAN_Z + 0.075), (0.006, FAN_Z + 0.1), (-0.006, FAN_Z + 0.1)], hub - 0.001, FAN_MARK, amb=0.8, dif=0.3)
    # The rim's shadow across the top of the bore, deepest under its top edge.
    arc = [math.pi * (0.04 + 0.92 * i / 24) for i in range(25)]
    shadow = [(OPENING_R * math.cos(a), FAN_Z + OPENING_R * math.sin(a)) for a in arc]
    shadow += [(OPENING_R * math.cos(a), FAN_Z + (OPENING_R - RIM_SHADOW) * math.sin(a)) for a in reversed(arc)]
    d.scene.poly([(x, y - 0.004, z) for x, z in shadow], HOLE, opacity=0.55)


def _fan(d):
    """The round opening: the bore and the fan down it, cut off by the rim wherever the bore's
    depth shifts them past the edge."""
    window = [d.camera.project((x, -0.002, z)) for x, z in circle(0.0, FAN_Z, OPENING_R, 48)]
    if not _inside(window[2], window[0], window[1]):
        window.reverse()
    inset = kit.Scene(d.camera)
    _fan_parts(Drawing(inset, "full" if d.detail else "thumb"))
    for item in inset.items:
        pts = _clip(item.points, window) if item.closed else item.points
        if len(pts) >= (3 if item.closed else 2):
            d.scene.items.append(dataclasses.replace(item, points=pts, layer=d.scene.layer))
    # The rim's edge, where the face turns into the bore.
    rim = [(x, -0.001, z) for x, z in circle(0.0, FAN_Z, OPENING_R, 48)]
    d.scene.line(rim + rim[:1], TRIM, 0.004)


def _arc(cx, cz, r, a0, a1, steps=8):
    return [(cx + r * math.cos(math.radians(a0 + (a1 - a0) * i / steps)), cz + r * math.sin(math.radians(a0 + (a1 - a0) * i / steps)))
            for i in range(steps + 1)]


# The logo's lowercase letters as strokes in a box one x-height tall, with each letter's advance:
# round geometric forms, "snap" in a heavy stroke and "maker" in a light one.
LOGO_LETTERS = {
    "s": (0.8, [_arc(0.4, 0.75, 0.25, 15, 270) + _arc(0.4, 0.25, 0.25, 90, -195)]),
    "n": (0.85, [[(0.0, 0.0), (0.0, 1.0)], [(0.0, 0.5)] + _arc(0.425, 0.575, 0.425, 180, 0) + [(0.85, 0.0)]]),
    "a": (0.95, [_arc(0.47, 0.5, 0.47, 0, 360, 16), [(0.95, 1.0), (0.95, 0.0)]]),
    "p": (0.95, [_arc(0.48, 0.5, 0.47, 0, 360, 16), [(0.0, 1.0), (0.0, -0.45)]]),
    "m": (1.3, [[(0.0, 0.0), (0.0, 1.0)], [(0.0, 0.6)] + _arc(0.325, 0.675, 0.325, 180, 0) + [(0.65, 0.0)],
                [(0.65, 0.6)] + _arc(0.975, 0.675, 0.325, 180, 0) + [(1.3, 0.0)]]),
    "k": (0.8, [[(0.0, 0.0), (0.0, 1.45)], [(0.78, 1.0), (0.0, 0.42)], [(0.28, 0.62), (0.8, 0.0)]]),
    "e": (0.95, [[(0.0, 0.5), (0.95, 0.5)] + _arc(0.475, 0.5, 0.475, 0, 315, 14)]),
    "r": (0.55, [[(0.0, 0.0), (0.0, 1.0)], [(0.0, 0.45)] + _arc(0.55, 0.45, 0.55, 180, 90)]),
}


def _logo(d):
    """The Snapmaker logo centred across the face, its x-height centred on LOGO_Z."""
    text, h = "snapmaker", LOGO_X_HEIGHT
    x = -(sum(LOGO_LETTERS[c][0] for c in text) * h + (len(text) - 1) * LOGO_GAP) / 2
    z = LOGO_Z - h / 2
    for i, letter in enumerate(text):
        advance, strokes = LOGO_LETTERS[letter]
        width = 0.0085 if i < 4 else 0.005
        for stroke in strokes:
            d.scene.line([(x + u * h, -0.002, z + v * h) for u, v in stroke], "#3c3e44", width)
        x += advance * h + LOGO_GAP


def draw_head(d):
    """The head itself, without its nozzle."""
    steps = 14 if d.detail else 4
    # The body stands behind the core seen from the front, in front of it seen from the back.
    parts = [_body, _foot, _core] if d.camera.view[1] < 0 else [_foot, _core, _body]
    for part in parts:
        part(d)
    if d.camera.view[1] < 0:
        _lever(d)
    # The white: the band over the core first, then the column in front of it.
    _loft(d, _band_sections(COLUMN_DEPTH, SHROUD_DEPTH, BAND_Z, steps), WHITE, skip_front=True, skip_back=True, **WHITE_LIGHT)
    _l_corner(d)
    _loft(d, _column_sections(steps), WHITE, skip_back=True, **WHITE_LIGHT)
    _deck(d)
    front = d.camera.view[1] < 0
    if front:
        _fan(d)
    if d.detail:
        _seam(d)
        _mark(d)
        if front:
            _logo(d)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    d.nozzle(TIP[0], TIP[1], 0.06, r_top=0.024, r_tip=0.008, z_tip=TIP[2])
    draw_head(d)


HEAD = HeadDef("snapmaker_u1", "SNAPMAKER_U1", draw_art, TIP, entry=ENTRY)
