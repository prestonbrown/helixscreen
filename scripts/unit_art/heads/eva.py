# SPDX-License-Identifier: GPL-3.0-or-later
"""EVA 2.4 with its standard front shroud and a BMG extruder, the whole head as the EVA 2.4 BMG assembly builds it.

At the front, a green shroud wedge round a 4010 hotend fan: an octagonal face with a diamond boss, a screw boss at
each fan corner and slanted vents in its right side, its sides falling back to a thin foot. Behind it the hotend's
dark mount and clamp, then the printed frame: a front plate, an open window and a rear block, joined by dark bars
over and under the window. A 5015 blower stands behind the frame, its outlet feeding a duct that runs forward under
the frame and splits into two curved arms that sweep round either side of the heater block to the nozzle. The black
BMG stands on the shroud with its chamfered corner, logo plate, idler lever up its right side and tension knob out to
the right, its stepper behind it; the cable guide's fingers stand up behind the stepper, and the belt-tension spool
sits out on the left.

The shroud's face, fan and screw bosses are traced off the line edges of the EVA 2.4.2 CAD render of the BMG build
(docs/assets/ALL.png in EVA-3D/eva-main, the top row's right-hand head, cropped at 1820,20). Everything else is
measured in millimetres off the EVA 2.4 BMG assembly itself (the Onshape document the EVA 2.4.2 BMG page links),
rendered square on from the front, back, sides, top and bottom, and set on the trace by the shroud they share: its
centre, its top and its front face. The BMG's front plate stands 14.4 mm behind the shroud's front, its foot 4.2 mm
below the shroud's top, and the filament runs straight down from its inlet to the nozzle. The printed parts take the
owner's color as main.
"""
import math

from .. import kit
from ..head import Drawing, HeadDef, circle
from . import dragonburner as db

# One px of the trace in head units; the head's drawn size comes from HEAD.size, not from this scale.
PX = 1.0 / (127.9 * 6.0)
CENTER, BASE_ROW = 170, 840  # the shroud's centre column, and the duct wings' underside


def _px(half, row):
    """A point given as its distance from the centre column and its row, in head units."""
    return (half * PX, (BASE_ROW - row) * PX)


def _y(px):
    return px * PX


# Millimetres off the assembly, placed on the trace by the shroud: its centre (x -0.5 mm) on CENTER, its top
# (z 87.7 mm) on row 420 and its front face (y -42.6 mm) at depth 0, at 5.33 px to the millimetre (the shroud's 45 mm
# across its 240 px).
MM, MM_X, MM_TOP, MM_FRONT, SHROUD_TOP_ROW = 5.33, -0.5, 87.7, -42.6, 420


def _mm(x, z):
    """A point given in the assembly's millimetres, across and up."""
    return _px((x - MM_X) * MM, SHROUD_TOP_ROW + (MM_TOP - z) * MM)


def _dmm(y):
    """A depth given in the assembly's millimetres, front to back."""
    return _y((y - MM_FRONT) * MM)


def mirror_half(left):
    """A symmetric outline from its traced left half, listed top to bottom as (half, row)."""
    right = [_px(h, r) for h, r in left]
    return [(-x, z) for x, z in right] + [(x, z) for x, z in reversed(right) if x != 0]


def _front(d, pts, y, color, stroke=None):
    d.scene.poly([(x, y, z) for x, z in pts], color, stroke=stroke if d.detail else None, sw=2.5 * PX)


# Shroud front, left half, top to bottom: the top edge's corner, the chamfer to the side, the side, the bottom chamfer.
SHROUD = [(52, 420), (80, 452), (98, 470), (107, 490), (114, 510), (120, 530), (120, 720), (111, 730), (90, 740), (82, 745)]
# The shroud's sides fall back from its face to these depths (mm) by height (mm): deep beside the BMG's foot, thin at
# its own foot.
SHROUD_BACK = [(26.0, -39.5), (31.0, -38.0), (40.0, -35.5), (50.0, -32.0), (60.0, -29.0), (70.0, -25.5), (78.0, -25.0),
               (84.0, -29.0), (90.0, -30.0)]
FAN_ROW, FAN_RING, FAN_LIP, FAN_BORE, FAN_HUB, BLADES = 617.5, 118, 115, 110, 70, 7
SCREW_HALF, SCREW_ROWS, BOSS_R, SCREW_R = 98, (521.5, 709), 19, 11
DIAMOND_ROW, DIAMOND_R = 461, 30
# Slanted vents in the shroud's right side, each as (y, z) at its two ends, mm, and their width.
VENTS, VENT_W = [((-26.5, 71.0), (-31.0, 66.5)), ((-30.5, 65.5), (-35.5, 61.5)), ((-34.0, 59.5), (-39.0, 55.5))], 2.2
# Socket screws standing out of the hotend mount's sides: the right one as (y, z, radius) out to RIGHT_KNOB_OUT, the
# left two out to LEFT_KNOB_OUT.
RIGHT_KNOB, RIGHT_KNOB_OUT = (-8.0, 41.5, 4.5), 27.0
LEFT_KNOBS, LEFT_KNOB_OUT = [(-20.0, 52.0, 2.8), (-20.0, 43.0, 2.8)], -28.0

# The BMG in the assembly's millimetres. Its front plate, as (x, z): the left side, the chamfered top left, the top and
# its small right chamfer, down to its foot behind the shroud's top. The body runs back square from it.
BMG = [(-25.9, 83.5), (-25.9, 121.25), (-12.75, 134.4), (-6.75, 136.75), (12.5, 136.75), (16.0, 133.25), (16.0, 83.5)]
BMG_Y = (-28.25, 4.85)
CAP = (-0.7, -17.65, 139.85, 3.55)  # x, y, top and radius of the filament inlet on top
BMG_SCREWS, SCREW_HEAD, SCREW_HEX = [(-20.4, 119.4), (-20.4, 88.5), (10.6, 88.5)], 3.2, 1.6
BADGE = [(-22.65, 108.25), (-15.75, 110.0), (5.85, 110.0), (12.75, 108.25), (12.75, 99.4), (5.85, 97.65), (-15.75, 97.65), (-22.65, 99.4)]
LOGO, LOGO_R = (-17.75, 103.75), 3.0
# The idler lever: a slab up the body's right side, x 14.25 to 18.75, its side outline as (y, z).
LEVER_X = (14.25, 18.75)
LEVER = [(-23.75, 102.75), (-3.75, 102.75), (-8.0, 154.0), (-9.0, 155.5), (-18.25, 155.5), (-19.25, 154.0)]
# The tension screw across the head through the lever: its collar, shaft and knob, as (x0, x1, radius), on one axis.
KNOB_AXIS = (-13.75, 131.85)  # y, z
COLLAR, SHAFT, KNOB = (18.75, 20.25, 3.6), (20.25, 29.75, 2.9), (29.75, 32.25, 6.1)
# The printed mount's right wall, beside the body behind the lever and falling away over the motor: x span, side
# outline as (y, z), and its two screw holes.
MOUNT_X = (16.0, 21.25)
MOUNT = [(-7.75, 83.0), (28.0, 83.0), (4.85, 123.0), (-7.75, 120.0)]
MOUNT_HOLES, MOUNT_HOLE_R = [(12.2, 105.5), (12.2, 95.0)], 1.6
# The stepper behind the BMG: x, y and z spans.
MOTOR = ((-26.0, 16.0), (7.0, 32.5), (83.0, 125.0))

# The heater block (its x and y in the assembly's millimetres), and the nozzle under the BMG's inlet.
BLOCK_X, BLOCK_ROWS, BLOCK_Y = (-13.0, 10.8), (753, 815), (-21.75, -12.0)
CARTRIDGE_ROW = 790
BRASS_ROWS, BRASS_R, TIP_ROW = (815, 832), 21, 850
# The hotend's mount behind the shroud, and the clamp on its right side with two screws: x, y and z spans (mm).
MOUNT_BLOCK = ((-19.0, 19.0), (-34.0, -5.0), (31.0, 72.0))
CLAMP, CLAMP_SCREWS = ((15.0, 21.0), (-11.0, -5.0), (32.0, 51.0)), [(-8.0, 49.0), (-8.0, 34.5)]
# The printed frame (mm), all FRAME_X wide: its front plate, the dark bars over and under the window, and the rear
# plate and block as one side outline (y, z).
FRAME_X = (-23.0, 23.0)
FRONT_PLATE = ((-5.0, 0.0), (26.0, 83.0))
TOP_BAR, LOW_BAR = ((0.0, 27.0), (75.0, 83.0)), ((-10.0, 27.0), (26.0, 34.0))
REAR_FRAME = [(27.0, 12.0), (32.0, 12.0), (32.0, 30.0), (45.5, 30.0), (45.5, 63.5), (32.0, 83.0), (27.0, 83.0)]
# On the rear block's right side: a nut in a square pocket (y and z spans), and a socket screw (y, z, radius).
NUT_POCKET, NUT_R, REAR_SCREW = ((28.5, 42.0), (47.0, 58.5)), 4.0, (37.0, 38.5, 3.7)
# The blower's mounting lug beside the rear block: a cylinder front to back, as x, z, radius and y span.
LUG = (26.0, 72.0, 4.2, (35.0, 46.5))
# The 5015 blower behind the frame, its outline across (x, z) and its y span.
BLOWER = [(0.0, 88.0), (-12.0, 87.5), (-20.0, 84.0), (-25.0, 78.0), (-28.0, 70.0), (-28.5, 62.0), (-27.0, 55.0),
          (-24.0, 49.0), (-20.0, 45.0), (-14.0, 42.0), (10.0, 31.0), (21.0, 47.0), (23.0, 52.0), (23.0, 66.0),
          (18.0, 78.0), (10.0, 85.0)]
BLOWER_Y = (46.5, 61.5)
# The duct from the blower's outlet, running forward under the frame: its side outline (y, z), TRUNK_HALF either side.
TRUNK = [(-3.0, 12.0), (45.0, 12.0), (52.0, 13.5), (57.5, 17.0), (61.0, 22.0), (62.5, 28.0), (62.5, 31.0), (47.0, 31.0),
         (45.0, 26.0), (-3.0, 26.0)]
TRUNK_HALF = 12.0
# The right duct arm's centreline (x, y, z) and its half-width and half-height there, from the trunk round the
# heater block to its outlet beside the nozzle; the left arm mirrors it.
ARM = [((6.0, 13.0, 20.0), 5.5, 5.5), ((12.0, 5.0, 20.0), 5.0, 5.5), ((18.0, -1.0, 20.0), 4.6, 5.2),
       ((23.5, -7.0, 19.5), 4.2, 4.8), ((26.0, -13.0, 18.5), 3.8, 4.2), ((25.0, -18.5, 17.0), 3.3, 3.6),
       ((21.5, -21.0, 15.0), 2.9, 3.0), ((18.5, -19.5, 13.5), 2.6, 2.6)]
# The belt-tension spool on the left, upright: centre (x, y), its flange and core radii, and its z spans.
SPOOL, SPOOL_R, SPOOL_CORE_R = (-38.0, -6.0), 8.0, 6.5
SPOOL_FLANGES, SPOOL_CORE = [(76.0, 78.0), (87.0, 89.0)], (78.0, 87.0)
# The cable guide behind the stepper: a dark post, and four C-shaped fingers opening backwards round one centre.
GUIDE_POST = ((-8.0, 7.0), (35.0, 43.3), (86.0, 118.0))
FINGER_C, FINGER_R, FINGER_GAP = (-0.5, 53.5), (6.8, 10.5), 38.0
FINGERS = [(97.0, 101.0), (104.3, 108.3), (111.7, 115.7), (119.2, 123.2)]
GUIDE_SPINE = ((-3.0, 3.0), (43.0, 47.0), (97.0, 123.2))

# Render colors read off the CAD view.
FACE, SIDE, WING_GREEN, LIP = "#479800", "#449000", "#52ae00", "#6ed512"
WELL, BLADE, HUB, MARK, OUTLINE = "#252525", "#3a3a3a", "#272727", "#0d1c00", "#050505"
SCREW, SOCKET = "#0b0b0a", "#3a3a3a"
BMG_FACE, BMG_SIDE, BADGE_FACE, BONDTECH = "#2d2d2d", "#222222", "#2a2a2a", "#b8452a"
LEVER_FACE, LEVER_SIDE, SHAFT_COLOR, KNOB_COLOR = "#303030", "#424242", "#9a9a9a", "#2c2c2c"
BLOCK, BRASS, KNOB_DARK, REAR_DARK = "#8b8b8b", "#8f6c08", "#292929", "#1c1c1c"
BLOWER_DARK, BAR_DARK = "#2e3034", "#232323"

TIP = (_mm(CAP[0], 0)[0], _dmm(CAP[1]), (BASE_ROW - TIP_ROW) * PX)
ENTRY = (TIP[0], TIP[1], _mm(0, CAP[2])[1])


def _p(x, y, z):
    """A point given in the assembly's millimetres."""
    px, pz = _mm(x, z)
    return (px, _dmm(y), pz)


def _box(d, xs, ys, zs, color, **kw):
    """A box given by its x, y and z spans in millimetres."""
    (a, b), (c, e) = _mm(xs[0], zs[0]), _mm(xs[1], zs[1])
    d.solid([(a, b), (c, b), (c, e), (a, e)], _dmm(ys[0]), _dmm(ys[1]), color, **kw)


def _hull(d, faces, color, **kw):
    """Faces of one convex-ish part, each as (points, outward normal): the camera-facing ones, far to near."""
    view = d.camera.view
    seen = [pts for pts, n in faces if sum(a * b for a, b in zip(n, view)) > 0]
    seen.sort(key=lambda pts: sum(sum(a * b for a, b in zip(q, view)) for q in pts) / len(pts))
    for pts in seen:
        d.facet(pts, color, **kw)


def _blower(d):
    outline = [_mm(x, z) for x, z in BLOWER]
    d.solid(outline, _dmm(BLOWER_Y[0]), _dmm(BLOWER_Y[1]), BLOWER_DARK, amb=0.8, dif=0.35, spec=0.1)


def _c_ring(cx, cy, r_in, r_out, gap, steps=14):
    """A C in the (x, y) plane opening towards +y by gap degrees either side, counter-clockwise."""
    a0, a1 = math.radians(90 + gap), math.radians(450 - gap)
    outer = [(cx + r_out * math.cos(a0 + (a1 - a0) * i / steps), cy + r_out * math.sin(a0 + (a1 - a0) * i / steps)) for i in range(steps + 1)]
    inner = [(cx + r_in * math.cos(a1 - (a1 - a0) * i / steps), cy + r_in * math.sin(a1 - (a1 - a0) * i / steps)) for i in range(steps + 1)]
    return outer + inner


def _upright(d, foot, z0, z1, color):
    """A counter-clockwise (x, y) outline in millimetres stood from z0 to z1: its sides far to near, then its top."""
    pts = [(_mm(x, 0)[0], _dmm(y)) for x, y in foot]
    zb, zt = _mm(0, z0)[1], _mm(0, z1)[1]
    faces = []
    for a, b in zip(pts, pts[1:] + pts[:1]):
        n = (b[1] - a[1], -(b[0] - a[0]), 0.0)
        faces.append(([(a[0], a[1], zb), (b[0], b[1], zb), (b[0], b[1], zt), (a[0], a[1], zt)], n))
    _hull(d, faces, color, amb=0.7, dif=0.5, spec=0.15)
    d.facet([(x, y, zt) for x, y in pts], color, amb=0.7, dif=0.5, spec=0.15)


def _cable_guide(d):
    _box(d, *GUIDE_POST, REAR_DARK, amb=0.8, dif=0.3, spec=0.05)
    with d.scene.painted("main"):
        _box(d, *GUIDE_SPINE, SIDE, amb=0.7, dif=0.5, spec=0.1)
        for z0, z1 in FINGERS:
            _upright(d, _c_ring(*FINGER_C, *FINGER_R, FINGER_GAP), z0, z1, WING_GREEN)


def _trunk(d):
    x0, x1 = _mm(-TRUNK_HALF, 0)[0], _mm(TRUNK_HALF, 0)[0]
    with d.scene.painted("main"):
        _slab_x(d, [(_dmm(y), _mm(0, z)[1]) for y, z in TRUNK], x0, x1, SIDE, WING_GREEN)


def _frame(d):
    """The printed frame behind the hotend: rear plate and block, the dark bars, the front plate."""
    x0, x1 = (_mm(x, 0)[0] for x in FRAME_X)
    with d.scene.painted("main"):
        _slab_x(d, [(_dmm(y), _mm(0, z)[1]) for y, z in REAR_FRAME], x0, x1, SIDE, SIDE)
        x, z, r, (y0, y1) = LUG
        cx, cz = _mm(x, z)
        d.solid(circle(cx, cz, r * MM * PX, 16), _dmm(y0), _dmm(y1), SIDE, amb=0.7, dif=0.5, spec=0.1)
    d.disc(cx, cz, r * 0.45 * MM * PX, _dmm(y0) - 0.0005, SCREW, sides=6)
    face = x1 + 0.0005
    if d.detail:
        (ya, yb), (za, zb) = NUT_POCKET
        d.scene.poly([(face, _dmm(y), _mm(0, z)[1]) for y, z in ((ya, za), (yb, za), (yb, zb), (ya, zb))], REAR_DARK)
        ring = db._hexagon(_dmm((ya + yb) / 2), _mm(0, (za + zb) / 2)[1], NUT_R * MM * PX)
        d.scene.poly([(face + 0.0005, y, z) for y, z in ring], KNOB_DARK, stroke=OUTLINE, sw=1.5 * PX)
    y, z, r = REAR_SCREW
    ring = circle(_dmm(y), _mm(0, z)[1], r * MM * PX, 16)
    d.scene.poly([(face, cy, cz) for cy, cz in ring], SCREW)
    if d.detail:
        d.scene.poly([(face + 0.0005, cy, cz) for cy, cz in db._hexagon(_dmm(y), _mm(0, z)[1], r * 0.45 * MM * PX)], SOCKET)
    _box(d, FRAME_X, *TOP_BAR, BAR_DARK, amb=0.8, dif=0.3, spec=0.05)
    _box(d, FRAME_X, *LOW_BAR, BAR_DARK, amb=0.8, dif=0.3, spec=0.05)
    with d.scene.painted("main"):
        _box(d, FRAME_X, *FRONT_PLATE, SIDE, amb=0.7, dif=0.5, spec=0.1)


def _hotend_mount(d):
    _box(d, *MOUNT_BLOCK, REAR_DARK, amb=0.8, dif=0.3, spec=0.05)
    _box(d, *CLAMP, KNOB_DARK, amb=0.8, dif=0.35, spec=0.1)
    face = _mm(CLAMP[0][1], 0)[0] + 0.0005
    for y, z in CLAMP_SCREWS:
        ring = circle(_dmm(y), _mm(0, z)[1], 2.5 * MM * PX, 12)
        d.scene.poly([(face, cy, cz) for cy, cz in ring], SCREW)


def _spool(d):
    (x, y), r = SPOOL, SPOOL_R * MM * PX
    cx, cy = _mm(x, 0)[0], _dmm(y)
    with d.scene.painted("main"):
        for (z0, z1), rr in ((SPOOL_FLANGES[0], r), (SPOOL_CORE, SPOOL_CORE_R * MM * PX), (SPOOL_FLANGES[1], r)):
            d.tube(cx, cy, _mm(0, z0)[1], _mm(0, z1)[1], rr, WING_GREEN, sides=18)
    if d.detail:
        top = _mm(0, SPOOL_FLANGES[1][1])[1] + 0.0005
        d.scene.poly([(hx, hy, top) for hx, hy in db._hexagon(cx, cy, 2.2 * MM * PX)], "#2a4a00")


def _catmull(pts, steps):
    """A smooth curve through pts, steps samples between each pair."""
    out = []
    ext = [pts[0]] + pts + [pts[-1]]
    for i in range(1, len(ext) - 2):
        p0, p1, p2, p3 = ext[i - 1], ext[i], ext[i + 1], ext[i + 2]
        for k in range(steps):
            t = k / steps
            out.append(tuple(0.5 * (2 * b + (-a + c) * t + (2 * a - 5 * b + 4 * c - e) * t * t + (-a + 3 * b - 3 * c + e) * t ** 3)
                             for a, b, c, e in zip(p0, p1, p2, p3)))
    out.append(pts[-1])
    return out


def _arm(d, side):
    """One duct arm: an oval tube swept along its centreline, side -1 for the left arm."""
    path = [((side * x, y, z), rh, rv) for (x, y, z), rh, rv in ARM]
    centre = _catmull([p for p, _, _ in path], 5)
    radii = _catmull([(rh, rv) for _, rh, rv in path], 5)
    sides = 16
    rings = []
    for i, (c, (rh, rv)) in enumerate(zip(centre, radii)):
        a, b = centre[max(i - 1, 0)], centre[min(i + 1, len(centre) - 1)]
        t = kit.norm(tuple(q - p for p, q in zip(a, b)))
        h = kit.norm((t[1], -t[0], 0.0))
        v = (h[1] * t[2] - h[2] * t[1], h[2] * t[0] - h[0] * t[2], h[0] * t[1] - h[1] * t[0])
        if v[2] < 0:
            v = tuple(-q for q in v)
        ring = [tuple(c[k] + rh * math.cos(2 * math.pi * j / sides) * h[k] + rv * math.sin(2 * math.pi * j / sides) * v[k] for k in range(3))
                for j in range(sides)]
        rings.append([_p(*q) for q in ring])
    faces = []
    for c0, c1, r0, r1 in zip(centre, centre[1:], rings, rings[1:]):
        mid = _p(*[(a + b) / 2 for a, b in zip(c0, c1)])
        for j in range(sides):
            quad = [r0[j], r0[(j + 1) % sides], r1[(j + 1) % sides], r1[j]]
            m = [sum(q[k] for q in quad) / 4 for k in range(3)]
            faces.append((quad, tuple(m[k] - mid[k] for k in range(3))))
    end, before = _p(*centre[-1]), _p(*centre[-2])
    faces.append((rings[-1], tuple(a - b for a, b in zip(end, before))))
    with d.scene.painted("main"):
        _hull(d, faces, WING_GREEN, amb=0.6, dif=0.45, spec=0.1)


def _slab_x(d, outline, x0, x1, color, face):
    """An outline in the (y, z) plane run across the head from x0 to x1: its edges, then its outer face at x1."""
    pts = outline if sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(outline, outline[1:] + outline[:1])) > 0 else outline[::-1]
    for a, b in zip(pts, pts[1:] + pts[:1]):
        # The edge's outward normal in (y, z); only edges turned towards the camera are drawn.
        n = (0.0, b[1] - a[1], -(b[0] - a[0]))
        if sum(p * q for p, q in zip(n, d.camera.view)) > 0:
            d.facet([(x0, a[0], a[1]), (x1, a[0], a[1]), (x1, b[0], b[1]), (x0, b[0], b[1])], color, amb=0.8, dif=0.3, spec=0.05)
    d.facet([(x1, y, z) for y, z in pts], face, amb=0.85, dif=0.3, spec=0.1)


def _motor(d):
    (x0, x1), (y0, y1), (z0, z1) = MOTOR
    (a, b), (c, e) = _mm(x0, z0), _mm(x1, z1)
    d.solid([(a, b), (c, b), (c, e), (a, e)], _dmm(y0), _dmm(y1), REAR_DARK, amb=0.8, dif=0.3, spec=0.05)


def _mount(d):
    x0, x1 = (_mm(x, 0)[0] for x in MOUNT_X)
    _slab_x(d, [(_dmm(y), _mm(0, z)[1]) for y, z in MOUNT], x0, x1, BMG_SIDE, BMG_SIDE)
    if d.detail:
        for y, z in MOUNT_HOLES:
            ring = circle(_dmm(y), _mm(0, z)[1], MOUNT_HOLE_R * MM * PX, 12)
            d.scene.poly([(x1 + 0.0005, cy, cz) for cy, cz in ring], SCREW, stroke=OUTLINE, sw=1.5 * PX)


def _bmg(d):
    outline = [_mm(x, z) for x, z in BMG]
    y0, y1 = (_dmm(y) for y in BMG_Y)
    d.solid(outline, y0, y1, BMG_SIDE, amb=0.8, dif=0.3, spec=0.05)
    _front(d, outline, y0 - 0.0005, BMG_FACE, OUTLINE)
    x, y, top, r = CAP
    d.tube(ENTRY[0], ENTRY[1], _mm(0, BMG[3][1])[1], _mm(0, top)[1], r * MM * PX, "#1a1a1a")
    y = y0 - 0.001
    if d.detail:
        _front(d, [_mm(*p) for p in BADGE], y, BADGE_FACE, OUTLINE)
        cx, cz = _mm(*LOGO)
        d.disc(cx, cz, LOGO_R * MM * PX, y - 0.0005, BONDTECH, sides=16)
        d.disc(cx, cz, LOGO_R * 0.5 * MM * PX, y - 0.001, BADGE_FACE, sides=12)
    for p in BMG_SCREWS:
        cx, cz = _mm(*p)
        d.disc(cx, cz, SCREW_HEAD * MM * PX, y, SCREW, sides=16)
        if d.detail:
            d.disc(cx, cz, SCREW_HEX * MM * PX, y - 0.0005, SOCKET, sides=6)


def _lever(d):
    x0, x1 = (_mm(x, 0)[0] for x in LEVER_X)
    _slab_x(d, [(_dmm(y), _mm(0, z)[1]) for y, z in LEVER], x0, x1, LEVER_SIDE, LEVER_FACE)
    cy, cz = _dmm(KNOB_AXIS[0]), _mm(0, KNOB_AXIS[1])[1]
    for (a, b, r), color, cap in ((COLLAR, SHAFT_COLOR, SHAFT_COLOR), (SHAFT, SHAFT_COLOR, SHAFT_COLOR), (KNOB, KNOB_COLOR, "#3a3a3a")):
        db._cylinder_x(d, cy, cz, r * MM * PX, _mm(a, 0)[0], _mm(b, 0)[0], color, cap, n=24 if r > 5 else 12)


def _hotend(d):
    d.nozzle(TIP[0], TIP[1], _px(0, BRASS_ROWS[1])[1], r_top=12 * PX, r_tip=4 * PX, z_tip=TIP[2])
    d.tube(TIP[0], TIP[1], _px(0, BRASS_ROWS[1])[1], _px(0, BRASS_ROWS[0])[1], BRASS_R * PX, BRASS)
    (x0, _), (x1, _) = _mm(BLOCK_X[0], 0), _mm(BLOCK_X[1], 0)
    z0, z1 = _px(0, BLOCK_ROWS[0])[1], _px(0, BLOCK_ROWS[1])[1]
    y0, y1 = _dmm(BLOCK_Y[0]), _dmm(BLOCK_Y[1])
    d.solid([(x0, z0), (x1, z0), (x1, z1), (x0, z1)], y0, y1, BLOCK, amb=0.75, dif=0.35, spec=0.1)
    if d.detail:
        z = _px(0, CARTRIDGE_ROW)[1]
        d.scene.line([(x0, y0 - 0.001, z), (x1, y0 - 0.001, z)], "#505050", 3 * PX)
    db._cylinder_x(d, (y0 + y1) / 2, _px(0, CARTRIDGE_ROW)[1], 10 * PX, x1, x1 + 8 * PX, "#c8c8c8", "#9a9a9a", n=12)


def _shroud_depth(z):
    """How far back (mm) the shroud's side reaches at height z (head units)."""
    zm = MM_TOP - (BASE_ROW - z / PX - SHROUD_TOP_ROW) / MM
    pts = SHROUD_BACK
    if zm <= pts[0][0]:
        return _dmm(pts[0][1])
    for (z0, y0), (z1, y1) in zip(pts, pts[1:]):
        if zm <= z1:
            return _dmm(y0 + (y1 - y0) * (zm - z0) / (z1 - z0))
    return _dmm(pts[-1][1])


def _shroud_sides(d, outline):
    """The shroud's sides, from its face back to the depth each height reaches."""
    area = sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(outline, outline[1:] + outline[:1]))
    pts = outline if area > 0 else outline[::-1]
    faces = []
    for a, b in zip(pts, pts[1:] + pts[:1]):
        ya, yb = _shroud_depth(a[1]), _shroud_depth(b[1])
        quad = [(a[0], 0.0, a[1]), (b[0], 0.0, b[1]), (b[0], yb, b[1]), (a[0], ya, a[1])]
        faces.append((quad, (b[1] - a[1], 0.0, -(b[0] - a[0]))))
    _hull(d, faces, SIDE, amb=0.7, dif=0.5, spec=0.1)


def _shroud(d):
    outline = mirror_half(SHROUD + [(0, SHROUD[-1][1])])
    fz = _px(0, FAN_ROW)[1]
    with d.scene.painted("main"):
        _shroud_sides(d, outline)
        _front(d, outline, -0.0005, FACE, OUTLINE)
        d.disc(0.0, fz, FAN_RING * PX, -0.001, OUTLINE, sides=48)
        d.disc(0.0, fz, FAN_LIP * PX, -0.0012, LIP, sides=48)
    # The fan sits back in its bezel: a dark well, curved blades from the hub to the rim, a large hub.
    d.disc(0.0, fz, FAN_BORE * PX, -0.0015, WELL, sides=48, amb=0.9, dif=0.2, spec=0.0)
    if d.detail:
        for i in range(BLADES):
            t = 2 * math.pi * i / BLADES + 0.3
            pts = []
            for k, s in ((FAN_HUB / FAN_BORE, 0.0), (0.8, 0.16), (0.97, 0.3), (0.97, 0.62), (0.8, 0.5), (FAN_HUB / FAN_BORE, 0.38)):
                pts.append((FAN_BORE * PX * k * math.cos(t + s), -0.002, fz + FAN_BORE * PX * k * math.sin(t + s)))
            d.scene.poly(pts, BLADE, stroke="#111111", sw=2 * PX)
    d.disc(0.0, fz, FAN_HUB * PX, -0.0025, HUB, sides=40, amb=0.85, dif=0.3, spec=0.05)
    if d.detail:
        d.scene.poly([(x, -0.0027, z) for x, z in circle(0.0, fz, FAN_HUB * PX, 40)], HUB, stroke=OUTLINE, sw=2.5 * PX)
    # Screw bosses at the fan's corners.
    for row in SCREW_ROWS:
        for s in (-1, 1):
            x, z = s * SCREW_HALF * PX, _px(0, row)[1]
            if d.detail:
                d.disc(x, z, (BOSS_R + 2) * PX, -0.002, OUTLINE, sides=20)
                with d.scene.painted("main"):
                    d.disc(x, z, BOSS_R * PX, -0.0022, FACE, sides=20)
            d.disc(x, z, SCREW_R * PX, -0.0025, SCREW, sides=16)
            if d.detail:
                d.disc(x, z, 5 * PX, -0.003, SOCKET, sides=6)
    # The diamond boss above the fan: a raised diamond ringed by a groove, a second groove inside.
    _, dz = _px(0, DIAMOND_ROW)
    for r, color, painted in ((DIAMOND_R, MARK, False), (DIAMOND_R - 5, FACE, True), (DIAMOND_R - 12, MARK, False), (DIAMOND_R - 16, FACE, True)):
        if not d.detail and r < DIAMOND_R - 5:
            break
        rr = r * PX
        pts = [(0.0, -0.002, dz + rr), (rr, -0.002, dz), (0.0, -0.002, dz - rr), (-rr, -0.002, dz)]
        if painted:
            with d.scene.painted("main"):
                d.scene.poly(pts, color)
        else:
            d.scene.poly(pts, color)
    # Slanted vents in the right side.
    if d.detail:
        x = 120 * PX + 0.001
        w = VENT_W / 2
        for (y0, z0), (y1, z1) in VENTS:
            pts = [(y0, z0 + w), (y0, z0 - w), (y1, z1 - w), (y1, z1 + w)]
            d.scene.poly([(x, _dmm(y), _mm(0, z)[1]) for y, z in pts], MARK)


def _side_knobs(d):
    y, z, r = RIGHT_KNOB
    cy, cz = _dmm(y), _mm(0, z)[1]
    x1 = _mm(RIGHT_KNOB_OUT, 0)[0]
    db._cylinder_x(d, cy, cz, r * MM * PX, _mm(CLAMP[0][1], 0)[0], x1, KNOB_DARK, KNOB_DARK, n=16)
    if d.detail:
        d.scene.poly([(x1 + 0.0005, hy, hz) for hy, hz in db._hexagon(cy, cz, r * 0.45 * MM * PX)], SOCKET)
    for y, z, r in LEFT_KNOBS:
        ring = circle(_dmm(y), _mm(0, z)[1], r * MM * PX, 12)
        x0, x1 = _mm(-19.0, 0)[0], _mm(LEFT_KNOB_OUT, 0)[0]
        for a, b in zip(ring, ring[1:] + ring[:1]):
            d.facet([(x0, a[0], a[1]), (x1, a[0], a[1]), (x1, b[0], b[1]), (x0, b[0], b[1])], KNOB_DARK)
        d.facet([(x1, cy2, cz2) for cy2, cz2 in ring], SOCKET)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _blower(d)
    _cable_guide(d)
    _trunk(d)
    _frame(d)
    _hotend_mount(d)
    _spool(d)
    _motor(d)
    _bmg(d)
    _mount(d)
    _lever(d)
    _arm(d, -1)
    _hotend(d)
    _arm(d, 1)
    _side_knobs(d)
    _shroud(d)


HEAD = HeadDef("eva", "EVA", draw_art, TIP, entry=ENTRY, size=1.29)
