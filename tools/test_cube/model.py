# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "scipy", "shapely", "scikit-image", "pillow", "manifold3d", "trimesh", "networkx"]
# ///
"""The HelixScreen test cube, 25.00 mm: writes its STL for one nozzle.

uv run tools/test_cube/model.py --nozzle 0.4 --out cube.stl [--small] [--parts DIR]

--small draws curves and slopes with fewer facets. docs/images/user/test-cube.stl, the file the
screen's QR code links to, is the 0.4 mm cube written with it.

--parts also writes the cube for several colors, as four STL files that share one origin:
the body, and the ribbon's blue, orange and red inlays, level with the top.
"""

import argparse
from dataclasses import dataclass
from pathlib import Path

import numpy as np
import ribbon
import trimesh
from manifold3d import CrossSection, JoinType, Manifold, Mesh, OpType
from PIL import Image
from scipy import ndimage
from shapely.affinity import scale, translate
from shapely.geometry import MultiLineString, Polygon
from shapely.geometry.polygon import orient
from shapely.ops import unary_union
from skimage import measure

LOGO = Path(__file__).resolve().parents[2] / "assets" / "images" / "helixscreen-logo.png"
SIZE = 25.0
CORNER = 2.5  # radius of the edges that are not sharp
# Upright edges left square, by the side they end: 0 front, 1 right, 2 back, 3 left. Pressure advance
# shows at a square edge. The front left one has nothing cut into it, and the back right one, the
# highest X and Y, holds the seam.
SHARP = (1, 3)
SEAM_OUT = 0.004  # mm the back right edge stands out, so the slicer's rearmost point is there
CHAMFER = 0.6


@dataclass
class Facets:
    """How finely curves and slopes are drawn."""

    outline: float = 0.004  # mm an outline may stray from its curve
    steps: int = 10         # of a sloped wall


FACETS = Facets()


@dataclass(frozen=True)
class Detail:
    """What one nozzle can draw. Widths are mm on the model."""

    ribbon: float   # length of the ribbon on the top face
    slits: int      # raised strands along each half of the ribbon
    slit: float     # a strand's width in the outline; bevel() takes RIBBON_OUT off each side
    fold: float     # the crease's, likewise
    taper: bool     # strands run out to a point
    bolder: float   # added to each side of the wordmark's strokes
    stroke: float   # of the axis letters
    tick: float     # of the Z marks, up the cube
    sunk: float     # depth of the wordmark. A letter's top edge prints over it, so it stays well
                    # under a line's width


RIBBON_OUT = 0.04
RIBBON_IN = 0.06
DETAIL = {
    "0.2": Detail(ribbon=20.5, slits=3, slit=0.56, fold=0.56, taper=True, bolder=0.0, stroke=1.05, tick=0.5, sunk=0.7),
    "0.4": Detail(ribbon=20.5, slits=3, slit=0.55, fold=0.55, taper=False, bolder=0.0, stroke=1.05, tick=0.5, sunk=0.7),
    "0.6": Detail(ribbon=19.8, slits=3, slit=0.76, fold=0.76, taper=False, bolder=0.05, stroke=1.25, tick=0.6, sunk=0.4),
    "0.8": Detail(ribbon=19.2, slits=2, slit=0.95, fold=0.95, taper=False, bolder=0.05, stroke=1.5, tick=0.8, sunk=0.45),
}


def cross_section(shape):
    shape = shape.simplify(FACETS.outline)
    rings = []
    for polygon in shape.geoms if hasattr(shape, "geoms") else [shape]:
        if polygon.geom_type == "Polygon" and polygon.area > 1e-4:
            polygon = orient(polygon)
            rings += [np.array(r.coords)[:-1] for r in [polygon.exterior, *polygon.interiors]]
    return CrossSection(rings)


def bevel(shape, depth, out, into):
    """A cutter below z=0: the shape grown by `out` at the surface, shrunk by `into` at the floor."""
    parts = []
    steps = FACETS.steps
    for i in range(steps):
        grown = out - (into + out) * (i + 0.5) / steps
        slab = cross_section(shape.buffer(grown, quad_segs=6))
        slab = slab.extrude(depth / steps + (1 if i == 0 else 0.002))
        parts.append(slab.translate([0, 0, -depth * (i + 1) / steps]))
    return Manifold.batch_boolean(parts, OpType.Add)


def on_side(cutter, side):
    """Lay a cutter drawn face-on (x right, y up, z out) onto a side: 0 front, 1 right, 2 back, 3 left."""
    half = SIZE / 2
    cutter = cutter.rotate([90, 0, 0]).translate([-half, -half, 0])
    return cutter.rotate([0, 0, 90 * side]).translate([half, half, 0])


def wordmark():
    """"Helix" and "Screen" as outlines, traced from the logo's lower part."""
    alpha = np.array(Image.open(LOGO).convert("RGBA"))[500:, :, 3] / 255.0
    margin, zoom, gap = 12, 3, 396  # gap: the logo column between the two words
    alpha = ndimage.gaussian_filter(np.pad(ndimage.zoom(alpha, zoom, order=1), margin), 2)
    traced = [Polygon(c[:, ::-1]).buffer(0) for c in measure.find_contours(alpha, 0.5) if len(c) > 40]
    glyphs = []
    for shape in sorted(traced, key=lambda p: -p.area):
        inside = next((i for i, g in enumerate(glyphs)
                       if Polygon(g.exterior).contains(shape.representative_point())), None)
        if inside is None:
            glyphs.append(shape)
        else:
            glyphs[inside] = glyphs[inside].difference(shape)
    split = margin + zoom * gap
    return [scale(unary_union([g for g in glyphs if (g.centroid.x < split) == left]), 1, -1, origin=(0, 0))
            for left in (True, False)]


def fitted(shape, center, width=None, height=None):
    x0, y0, x1, y1 = shape.bounds
    k = width / (x1 - x0) if width else height / (y1 - y0)
    middle = ((x0 + x1) / 2, (y0 + y1) / 2)
    return translate(scale(shape, k, k, origin=middle), center[0] - middle[0], center[1] - middle[1])


def stroke(lines, width):
    return MultiLineString(lines).buffer(width / 2, quad_segs=10)


def axis_letter(letter, height, center, width):
    w, h = height * 0.42, height / 2
    lines = {
        "X": [[(-w, -h), (w, h)], [(-w, h), (w, -h)]],
        "Y": [[(-w, h), (0, 0.04 * h)], [(w, h), (0, 0.04 * h)], [(0, 0.04 * h), (0, -h)]],
        "Z": [[(-w, h), (w, h), (-w, -h), (w, -h)]],
    }[letter]
    return translate(stroke(lines, width), *center)


def surface_path():
    """Points around the cube's sides, as (point, outward normal, distance), and one full turn's
    length. The path starts past the front left edge and ends before the Z marks. At a sharp edge
    the normal is the miter: its length keeps a groove's depth on both faces."""
    steps = 16
    path, along = [], 0.0
    for side in range(4):
        c, s = [(1, 0), (0, 1), (-1, 0), (0, -1)][side]
        turn = np.array([[c, -s], [s, c]])
        start = 0.0 if side - 1 in SHARP else CORNER
        flat = SIZE - start - (0.0 if side in SHARP else CORNER)
        points = [((start + flat * i / steps, 0), (0, -1), flat * i / steps) for i in range(steps + 1)]
        if side in SHARP:
            points[-1] = ((SIZE, 0), (1, -1), flat)
            length = flat
        else:
            quarter = np.pi * CORNER / 2
            for i in range(1, steps):
                a = -np.pi / 2 + np.pi / 2 * i / steps
                points.append(((SIZE - CORNER + CORNER * np.cos(a), CORNER + CORNER * np.sin(a)),
                               (np.cos(a), np.sin(a)), flat + quarter * i / steps))
            length = flat + quarter
        if side - 1 in SHARP:
            points = points[1:]  # the miter stands for both faces
        path += [(turn @ (np.array(p) - SIZE / 2) + SIZE / 2, turn @ np.array(o), along + d)
                 for p, o, d in points]
        last, along = along, along + length
    return [p for p in path if p[2] <= last + 14.5], along


def groove(start_z, rise=20, depth=0.75, half_top=0.62, half_floor=0.16, fade=16):
    """A helix groove around the sides that fades in and out."""
    path, turn = surface_path()
    length = path[-1][2]
    vertices = []
    for point, outward, along in path:
        size = np.clip(min(along, length - along) / fade, 0.04, 1) ** 0.7
        z = start_z + rise * along / turn
        wide, low = half_top * size, half_floor * size
        for u, v in ((-depth * size, -low), (-depth * size, low), (0, wide), (1, wide), (1, -wide), (0, -wide)):
            vertices.append([*(point + outward * u), z + v])
    n = len(path)
    faces = [[0, i, i + 1] for i in range(1, 5)]
    faces += [[6 * n - 6, 6 * n - 6 + i + 1, 6 * n - 6 + i] for i in range(1, 5)]
    for i in range(n - 1):
        for j in range(6):
            a, b = 6 * i + j, 6 * i + (j + 1) % 6
            faces += [[a, a + 6, b], [b, a + 6, b + 6]]
    mesh = trimesh.Trimesh(vertices, faces)
    mesh.fix_normals()
    cutter = Manifold(Mesh(mesh.vertices.astype("f4"), mesh.faces.astype("u4")))
    if not mesh.is_watertight or cutter.volume() <= 0:
        raise SystemExit("model: the groove is not a solid")
    return cutter


def blank():
    def square(inset):
        flat = SIZE - 2 * CORNER
        shape = CrossSection.square([flat, flat]).translate([CORNER, CORNER]).offset(
            CORNER - inset, JoinType.Round, 2, 96)
        for side in SHARP:
            low = {1: SIZE - CORNER - inset + SEAM_OUT, 3: inset}[side]
            shape += CrossSection.square([CORNER, CORNER]).translate([low, low])
        return shape

    return Manifold.batch_hull([
        square(CHAMFER).extrude(0.001),
        square(0).extrude(SIZE - 2 * CHAMFER).translate([0, 0, CHAMFER]),
        square(CHAMFER).extrude(0.001).translate([0, 0, SIZE - 0.001])])


def sides(detail):
    """The cube with everything but the top's ribbon."""
    helix, screen = wordmark()

    def word(shape):
        return on_side(bevel(shape.buffer(detail.bolder + 0.06).buffer(-0.06), detail.sunk, 0.17, 0.1), 0)

    def letter(name, center, side):
        return on_side(bevel(axis_letter(name, 6.4, center, detail.stroke), 0.75, 0.2, 0.3), side)

    cuts = [groove(3.4 + 1.75 * i) for i in (-1, 0, 1)]
    cuts += [word(fitted(helix, (SIZE / 2, 20.0), height=5.0)), word(fitted(screen, (SIZE / 2, 13.4), width=20.4))]
    cuts += [letter("Y", (8.6, 18.2), 1), letter("X", (16.4, 7.2), 2), letter("Z", (10.6, 9.2), 3)]
    for z, length in ((5, 1.8), (10, 3.2), (15, 1.8), (20, 3.2)):
        mark = stroke([[(SIZE - 3.2 - length, z), (SIZE - 3.2, z)]], detail.tick)
        cuts.append(on_side(bevel(mark, 0.6, 0.15, 0.1), 3))
    return blank() - Manifold.batch_boolean(cuts, OpType.Add)


def one_color(detail):
    """The ribbon is sunk with a wide floor, so its raised strands have sloped sides."""
    outline = ribbon.build(detail.ribbon, detail.slits, detail.slit, detail.fold, detail.taper)["all"]
    return sides(detail) - bevel(outline, 0.8, RIBBON_OUT, RIBBON_IN).translate([SIZE / 2, SIZE / 2, SIZE])


def several_colors(detail):
    """Straight walls, the ribbon filled level with the top."""
    shapes = ribbon.build(20.5, 3, 0.55, 0.5)
    depth = 0.6

    def slab(shape, over=0):
        return cross_section(shape).extrude(depth + over).translate([SIZE / 2, SIZE / 2, SIZE - depth])

    colors = ("blue", "orange", "red")
    body = sides(detail) - Manifold.batch_boolean([slab(shapes[c], 1) for c in colors], OpType.Add)
    return {"body": body, **{c: slab(shapes[c]) for c in colors}}


def save(solid, path):
    mesh = solid.to_mesh()
    mesh = trimesh.Trimesh(mesh.vert_properties[:, :3], mesh.tri_verts, process=True)
    if not mesh.is_watertight:
        raise SystemExit(f"model: {path.name} is not watertight")
    mesh.export(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--nozzle", choices=DETAIL, default="0.4")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--parts", type=Path, help="also write the four parts of the several-color cube here")
    parser.add_argument("--small", action="store_true", help="fewer facets, for a file people download")
    args = parser.parse_args()

    if args.small:
        FACETS.outline, FACETS.steps = 0.012, 3
    detail = DETAIL[args.nozzle]
    save(one_color(detail), args.out)
    if args.parts:
        args.parts.mkdir(parents=True, exist_ok=True)
        for name, solid in several_colors(detail).items():
            save(solid, args.parts / f"cube-{name}.stl")


if __name__ == "__main__":
    main()
