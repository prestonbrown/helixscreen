# SPDX-License-Identifier: GPL-3.0-or-later
"""Snapmaker U1 SnapSwap: four toolheads parked side by side in a dock along the back wall,
and the head in use on the carriage in front of them.

A parked head is a black box with a yellow strip down each front edge, a hand-warning sticker
low on its face and an orange latch tab on its top. Its own filament tube and cable leave its
top and rise out of the printer, so the four paths never meet. A nozzle block stands under each
bay, over a frosted purge tray the width of the dock. The carriage rides two X rods with a belt
beside each; it carries the white shroud and fan (the toolhead art's shell), so a parked head
never has one.

The carriage layer, baked at gate 0 and slid to the head in use, holds the head on the
carriage and, over its bay, the dock as it shows with that bay empty.
"""
from .. import kit
from ..head import Drawing, lofted_cover
from ..heads import snapmaker_u1 as u1_head
from ..kit import Item, TrayShellDef, UnitDef

# 1.0 is about 120 mm, read off the photos against a head's 40 mm width.
PITCH = 0.39
X0 = 0.3
HW, HD = 0.165, 0.28  # a parked head's half width and depth; its face is at y = 0
HZ0, HZ1 = 0.3, 0.86  # its bottom and top
WALL_Y0, WALL_Y1, WALL_Z0, WALL_Z1 = 0.3, 0.36, 0.12, 0.96
END = 0.27  # how far the dock reaches past the outer bays' centres
TRAY_Y0, TRAY_Y1, TRAY_Z0, TRAY_Z1 = -0.1, 0.3, 0.02, 0.15
ROD_Y, ROD_R, ROD_ZS = -0.16, 0.022, (0.4, 0.68)
BELT_ZS = (0.46, 0.62)
RISE = 0.34  # how far a head's tube climbs over its top before it leaves the drawing
TUBE_X, TUBE_Y = 0.02, 0.12  # the tube's fitting on a head's top, from its centre
TUBE_W, CABLE_W = 0.04, 0.03
# The carriage: the toolhead art's shell at this scale, its face this far in front of the rods.
HEAD_K = 0.6
HEAD_FRONT = -0.5
SHELL_DEPTH = 0.28  # the white shroud's depth, in the head art's units; the head is black behind it

BLACK, DOCK = "#3a3b40", "#2c2d31"  # greys that still read on a dark screen
TOP_PLATE = "#45464c"
YELLOW, ORANGE = "#e3c31c", "#e0772c"
STICKER_INK, SCREW = "#2a2a2a", "#b8bcc2"
ROD, BELT = "#8d9197", "#1d1d20"
TUBE, CABLE = "#a9adb2", "#18181b"
TRAY = "#dfe4e8"


def bay_x(i):
    return X0 + i * PITCH


def _box(sc, x0, x1, y0, y1, z0, z1, color, top=None, **kw):
    sc.prism([(x1, y0), (x1, y1), (x0, y1), (x0, y0)], z0, z1, color, **kw)
    sc.poly([(x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)], top or kit.shade(sc.camera, color, (0, 0, 1)))


def _face_rect(sc, x0, x1, z0, z1, color, y=-0.002, **kw):
    sc.poly([(x0, y, z0), (x1, y, z0), (x1, y, z1), (x0, y, z1)], color, **kw)


def _head(sc, x, detail):
    """A parked head, its face at y = 0."""
    _box(sc, x - HW, x + HW, 0.0, HD, HZ0, HZ1, BLACK, top=TOP_PLATE)
    for side in (-1, 1):
        edge = x + side * (HW - 0.008)
        _face_rect(sc, min(edge, edge - side * 0.018), max(edge, edge - side * 0.018), HZ0 + 0.04, HZ1 - 0.05, YELLOW)
    cz = HZ0 + 0.13
    if not detail:
        _face_rect(sc, x - 0.05, x + 0.05, cz - 0.04, cz + 0.05, YELLOW, y=-0.003)
    else:
        sc.poly([(x - 0.055, -0.003, cz - 0.04), (x + 0.055, -0.003, cz - 0.04), (x, -0.003, cz + 0.055)], YELLOW)
        sc.poly([(x - 0.012, -0.004, cz - 0.022), (x + 0.016, -0.004, cz - 0.022), (x + 0.004, -0.004, cz + 0.012)], STICKER_INK)
        for sx in (-0.1, 0.1):
            _face_rect(sc, x + sx - 0.014, x + sx + 0.014, cz - 0.014, cz + 0.014, SCREW, y=-0.003)
        _face_rect(sc, x - 0.014, x + 0.014, HZ1 - 0.17, HZ1 - 0.142, SCREW, y=-0.003)
        _face_rect(sc, x - 0.03, x + 0.03, HZ1 - 0.1, HZ1 - 0.07, "#141416", y=-0.003)
        _face_rect(sc, x - 0.09, x - 0.04, HZ1 - 0.3, HZ1 - 0.22, "#26272b", y=-0.003)
    # The latch tab at the front left of the top.
    _box(sc, x - HW + 0.02, x - HW + 0.08, 0.02, 0.09, HZ1, HZ1 + 0.035, ORANGE)


def _fitting(sc, x):
    """The collar the head's tube enters, on its top."""
    tx, ty = x + TUBE_X, TUBE_Y
    _box(sc, tx - 0.03, tx + 0.03, ty - 0.03, ty + 0.03, HZ1, HZ1 + 0.04, "#202125")


def _tube_path(x):
    """A head's tube from its fitting: straight up, then back over the dock."""
    tx = x + TUBE_X
    pts = [(tx, TUBE_Y, HZ1 + 0.04 + RISE * t) for t in (0.0, 0.5, 0.8)]
    pts += [(tx, TUBE_Y + 0.12, HZ1 + 0.04 + RISE * 1.05), (tx, TUBE_Y + 0.34, HZ1 + 0.04 + RISE * 1.18)]
    return pts


def _tube(sc, x, lane, color, detail):
    path = _tube_path(x)
    cable = [(px - 0.05, py + 0.05, pz) for px, py, pz in path]
    sc.line(cable, CABLE, CABLE_W)
    # Plain tube under the filament's tint, so an empty lane still shows its tube.
    sc.line(path, TUBE, TUBE_W)
    sc.line(path, color, TUBE_W, lane=lane)
    if detail:
        for z in (HZ1 + 0.14, HZ1 + 0.3):
            sc.line([(x + TUBE_X - 0.072, TUBE_Y + 0.05, z), (x + TUBE_X + 0.012, TUBE_Y, z)], "#111113", 0.022)


def _bar(sc, x0, x1, y, z, r, color):
    """A rod or belt along x, as a band facing the camera."""
    sc.poly([(x0, y, z - r), (x1, y, z - r), (x1, y, z + r), (x0, y, z + r)], color)


def _dock(sc, n, colors, detail, skip=(), extra_left=False):
    """Everything that stays put: the dock and its parked heads, the tray and the rods. skip names
    bays drawn empty; extra_left draws a head left of bay 0, as the bay before a gate shows it."""
    x_lo, x_hi = bay_x(0) - END, bay_x(n - 1) + END
    _box(sc, x_lo, x_hi, WALL_Y0, WALL_Y1, WALL_Z0, WALL_Z1, DOCK)
    with_tray = [(i, colors[i] if 0 <= i < n else "#ffffff") for i in range(-1 if extra_left else 0, n)]
    # The frosted purge tray, seen through.
    sc.poly([(x_lo + 0.04, TRAY_Y0, TRAY_Z0), (x_hi - 0.04, TRAY_Y0, TRAY_Z0), (x_hi - 0.04, TRAY_Y1, TRAY_Z0), (x_lo + 0.04, TRAY_Y1, TRAY_Z0)], kit.scale(TRAY, 0.78), 0.55)
    sc.poly([(x_lo + 0.04, TRAY_Y1, TRAY_Z0), (x_hi - 0.04, TRAY_Y1, TRAY_Z0), (x_hi - 0.04, TRAY_Y1, TRAY_Z1), (x_lo + 0.04, TRAY_Y1, TRAY_Z1)], kit.scale(TRAY, 0.7), 0.5)
    for i, _ in with_tray:
        x = bay_x(i)
        _box(sc, x - 0.07, x + 0.07, 0.04, 0.2, 0.17, 0.27, "#26272b")
    sc.poly([(x_lo + 0.04, TRAY_Y0, TRAY_Z0), (x_hi - 0.04, TRAY_Y0, TRAY_Z0), (x_hi - 0.04, TRAY_Y0, TRAY_Z1), (x_lo + 0.04, TRAY_Y0, TRAY_Z1)], TRAY, 0.45)
    sc.poly([(x_hi - 0.04, TRAY_Y0, TRAY_Z0), (x_hi - 0.04, TRAY_Y1, TRAY_Z0), (x_hi - 0.04, TRAY_Y1, TRAY_Z1), (x_hi - 0.04, TRAY_Y0, TRAY_Z1)], kit.scale(TRAY, 0.86), 0.55)
    sc.line([(x_lo + 0.04, TRAY_Y0, TRAY_Z1), (x_hi - 0.04, TRAY_Y0, TRAY_Z1)], "#f4f6f7", 0.012, 0.8)
    for i, color in with_tray:
        if i in skip:
            continue
        _head(sc, bay_x(i), detail)
        _fitting(sc, bay_x(i))
        if 0 <= i < n:
            _tube(sc, bay_x(i), i, color, detail)
    rod_lo, rod_hi = x_lo - 0.06, x_hi + 0.06
    for z in BELT_ZS:
        _bar(sc, rod_lo, rod_hi, ROD_Y + 0.03, z, 0.018, BELT)
    for z in ROD_ZS:
        _bar(sc, rod_lo, rod_hi, ROD_Y, z, ROD_R, kit.scale(ROD, 0.7))
        _bar(sc, rod_lo, rod_hi, ROD_Y - 0.001, z + ROD_R * 0.3, ROD_R * 0.4, ROD)


def _carriage_head(sc, detail):
    """The head in use at gate 0: its black body on the carriage, the white shroud over its front."""
    x = bay_x(0)
    k = HEAD_K
    origin = (x, HEAD_FRONT, HZ1 - u1_head.TOP * k)
    hs = kit.ScaledScene(sc, k, origin)
    d = Drawing(hs, "full" if detail else "thumb")
    # The carriage plate the rods run through, behind the head.
    back = HEAD_FRONT + u1_head.DEPTH * k
    _box(sc, x - 0.15, x + 0.15, back, ROD_Y + 0.04, ROD_ZS[0] - 0.06, ROD_ZS[1] + 0.06, "#26272b")
    _box(sc, x - u1_head.HALF_WIDTH * k * 0.94, x + u1_head.HALF_WIDTH * k * 0.94,
         HEAD_FRONT + SHELL_DEPTH * k, back, origin[2] + u1_head.BOTTOM * k, HZ1, BLACK)
    lofted_cover(d, u1_head._lean, u1_head._half_width, u1_head.CORNER_BEVEL, u1_head.BOTTOM, u1_head.TOP,
                 SHELL_DEPTH, u1_head.WHITE)
    u1_head._top_plate(d)
    u1_head._fan(d)
    if detail:
        hs.line([(-0.26, -0.001, u1_head.SEAM_Z), (0.26, -0.001, u1_head.SEAM_Z)], u1_head.TRIM, 0.005)
    return hs._pts([u1_head.HEAD.entry])[0]


# --- The empty bay: the dock drawn again without one head, inside where that head stood. ---

def _hull(points):
    pts = sorted(set(points))
    if len(pts) < 3:
        return pts

    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lower, upper = [], []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
            lower.pop()
        lower.append(p)
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
            upper.pop()
        upper.append(p)
    return lower[:-1] + upper[:-1]


def _inside(p, a, b):
    """p is on the left of a->b: inside a counter-clockwise polygon's edge."""
    return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]) >= 0


def _cut(p, q, a, b):
    """Where segment p-q crosses the line through a and b."""
    dx, dy = q[0] - p[0], q[1] - p[1]
    ex, ey = b[0] - a[0], b[1] - a[1]
    den = dx * ey - dy * ex
    t = ((a[0] - p[0]) * ey - (a[1] - p[1]) * ex) / den
    return (p[0] + t * dx, p[1] + t * dy)


def _clip_polygon(poly, clip):
    """poly cut to the convex counter-clockwise polygon clip (Sutherland-Hodgman)."""
    out = list(poly)
    for a, b in zip(clip, clip[1:] + clip[:1]):
        src, out = out, []
        for p, q in zip(src, src[1:] + src[:1]):
            if _inside(q, a, b):
                if not _inside(p, a, b):
                    out.append(_cut(p, q, a, b))
                out.append(q)
            elif _inside(p, a, b):
                out.append(_cut(p, q, a, b))
        if not out:
            break
    return out


def _clip_polyline(line, clip):
    """The runs of an open polyline inside the convex counter-clockwise polygon clip."""
    runs, run = [], []
    for p, q in zip(line, line[1:]):
        t0, t1 = 0.0, 1.0
        for a, b in zip(clip, clip[1:] + clip[:1]):
            fp = (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])
            fq = (b[0] - a[0]) * (q[1] - a[1]) - (b[1] - a[1]) * (q[0] - a[0])
            if fp < 0 and fq < 0:
                t0, t1 = 1.0, 0.0
                break
            if fp < 0 or fq < 0:
                t = fp / (fp - fq)
                t0, t1 = (max(t0, t), t1) if fp < 0 else (t0, min(t1, t))
        if t0 >= t1:
            if run:
                runs.append(run)
            run = []
            continue
        a = (p[0] + (q[0] - p[0]) * t0, p[1] + (q[1] - p[1]) * t0)
        b = (p[0] + (q[0] - p[0]) * t1, p[1] + (q[1] - p[1]) * t1)
        if not run:
            run = [a]
        run.append(b)
        if t1 < 1.0:
            runs.append(run)
            run = []
    if run:
        runs.append(run)
    return runs


def _silhouette(scene, draw):
    """The convex outline, in screen points, of what draw puts in a scene."""
    probe = kit.Scene(scene.camera)
    draw(probe)
    return _hull([p for i in probe.items for p in i.points])


def _empty_bay(scene, n, colors, detail):
    """Over bay 0, the dock as it shows with that bay's head on the carriage: everything that
    head hid, where the head next to it does not stand in front."""
    gone = _silhouette(scene, lambda s: _head(s, bay_x(0), detail))
    neighbour = _silhouette(scene, lambda s: (_head(s, bay_x(1), detail), _fitting(s, bay_x(1))))
    # Outside the neighbour: one convex piece of the bay per edge of its outline.
    pieces = []
    for a, b in zip(neighbour, neighbour[1:] + neighbour[:1]):
        piece = _clip_polygon(gone, _outside(a, b, gone))
        if len(piece) >= 3:
            pieces.append(piece)
    without = kit.Scene(scene.camera)
    # The neighbour stands outside every piece, so it is left out rather than cut at its edge.
    _dock(without, n, colors, detail, skip=(0, 1), extra_left=True)
    for item in without.items:
        if item.lane is not None or item.blur:
            continue
        for piece in pieces:
            if item.closed:
                pts = _clip_polygon(item.points, piece)
                runs = [pts] if len(pts) >= 3 else []
            else:
                runs = [r for r in _clip_polyline(item.points, piece) if len(r) >= 2]
            for pts in runs:
                scene.items.append(Item(pts, item.fill, item.opacity, item.stroke, item.stroke_width, item.closed,
                                        "carriage", None, item.tag))


def _outside(a, b, around):
    """A counter-clockwise triangle on the outer side of edge a->b, large enough to hold around."""
    reach = 10 * max(abs(c) for p in around for c in p) + 10
    ex, ey = b[0] - a[0], b[1] - a[1]
    length = (ex * ex + ey * ey) ** 0.5 or 1.0
    nx, ny = ey / length, -ex / length  # right of a->b: outside a counter-clockwise outline
    ux, uy = ex / length, ey / length
    p0 = (a[0] - ux * reach, a[1] - uy * reach)
    p1 = (b[0] + ux * reach, b[1] + uy * reach)
    p2 = ((p0[0] + p1[0]) / 2 + nx * reach * 2, (p0[1] + p1[1]) / 2 + ny * reach * 2)
    return _hull([p0, p1, p2])


def draw_art(scene, colors, tier):
    detail = tier == "full"
    n = len(colors)
    scene.margin = 0.04
    _dock(scene, n, colors, detail)

    scene.layer = "carriage"
    _empty_bay(scene, n, colors, detail)
    entry = _carriage_head(scene, detail)
    # The head's own tube and cable, from its top up to where its parked tube would rise from.
    x = bay_x(0)
    join = (x + TUBE_X, TUBE_Y, HZ1 + 0.04 + RISE * 0.5)
    mid = (entry[0], entry[1] + 0.04, entry[2] + 0.16)
    scene.line([(p[0] - 0.05, p[1] + 0.05, p[2]) for p in (entry, mid, join)], CABLE, CABLE_W)
    scene.line([entry, mid, join], TUBE, TUBE_W)
    scene.layer = "back"


def _step(gates):
    return (PITCH, 0.0, 0.0)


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
        body=0x2C2D31,
        panel=0x3A3B40,
        rail=0x8D9197,
        accent=0xE0772C,
        plain_tray=True,
        combiner="parallel",
    ),
    lane_variants=(4,),
    carriage_step=_step,
)
