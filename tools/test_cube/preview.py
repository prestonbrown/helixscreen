# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "pillow"]
# ///
"""Draws shipped toolpaths as they print, every line at its real width: top, front, left, right, back.

uv run tools/test_cube/preview.py out.png assets/test_cube/cube_n04.gcode.gz ...

Also prints how far any extrusion reaches past the 25 mm cube, which a caliper would feel.
"""

import gzip
import math
import re
import sys

import numpy as np
from PIL import Image, ImageDraw

WORD = re.compile(r"([XYZE])(-?\d*\.?\d+)")
SIZE = 25.0
PIXEL = 0.03
PIXELS = int((SIZE + 1) / PIXEL)
FILAMENT_AREA = math.pi * 1.75 ** 2 / 4


def layers(path):
    """The extruded lines by height: (x0, y0, x1, y1, width as if square-edged, layer height)."""
    x = y = z = 0.0
    found = {}
    with gzip.open(path, "rt") as lines:
        for line in lines:
            if line[:3] not in ("G1 ", "G0 "):
                continue
            words = {k: float(v) for k, v in WORD.findall(line)}
            nx, ny, z = words.get("X", x), words.get("Y", y), words.get("Z", z)
            if words.get("E", 0) > 0 and math.hypot(nx - x, ny - y) > 0.02:
                found.setdefault(round(z, 3), []).append((x, y, nx, ny, words["E"]))
            x, y = nx, ny
    result, below = [], 0.0
    for z in sorted(found):
        height = z - below
        below = z
        result.append((z, [(a, b, c, d, e * FILAMENT_AREA / (math.hypot(c - a, d - b) * height), height)
                           for a, b, c, d, e in found[z]]))
    return result


def overreach(sliced):
    """The most any line's edge passes the cube's face."""
    worst = 0.0
    for _, lines in sliced:
        for x0, y0, x1, y1, width, height in lines:
            # A round-edged line is wider than a square-edged one of the same volume.
            edge = (width + height * (1 - math.pi / 4)) / 2
            worst = max(worst, max(abs(v) for v in (x0, y0, x1, y1)) + edge - SIZE / 2)
    return worst


def raster(lines):
    image = Image.new("1", (PIXELS, PIXELS))
    draw = ImageDraw.Draw(image)
    for *ends, width, _ in lines:
        r = width / 2 / PIXEL
        p = [v / PIXEL + PIXELS / 2 for v in ends]
        draw.line(p, fill=1, width=max(1, round(2 * r)))
        for i in (0, 2):
            draw.ellipse((p[i] - r, p[i + 1] - r, p[i] + r, p[i + 1] + r), fill=1)
    return np.array(image)


def shade(surface, step_up):
    up, across = np.gradient(surface, step_up, PIXEL)
    normal = np.dstack([-across, -up, np.ones_like(surface)])
    normal /= np.linalg.norm(normal, axis=2)[:, :, None]
    light = np.array([-0.5, 0.6, 0.65])
    return 0.25 + 0.75 * np.clip(normal @ (light / np.linalg.norm(light)), 0, 1)


def views(sliced):
    heights = np.array([z for z, _ in sliced])
    solid = np.array([raster(lines) for _, lines in sliced])
    top = np.zeros((PIXELS, PIXELS))
    for z, layer in zip(heights, solid):
        top[layer] = z
    image = shade(top, PIXEL) * np.clip(1 + (top - heights[-1]) * 0.45, 0.25, 1)
    image[top == 0] = 0
    result = [image[::-1]]

    rows = np.linspace(0, heights[-1], PIXELS)
    layer_of = np.clip(np.searchsorted(heights, rows), 0, len(heights) - 1)
    # Each view as (layer, into the cube, across).
    for view in (solid, solid.transpose(0, 2, 1)[:, :, ::-1], solid[:, :, ::-1].transpose(0, 2, 1),
                 solid[:, ::-1, ::-1]):
        filled = view.any(1)[layer_of]
        depth = np.minimum(view.argmax(1) * PIXEL, 3.5)[layer_of]
        image = shade(-depth, rows[1]) * np.clip(1 - (depth - np.median(depth[filled])) * 0.55, 0.3, 1)
        image[~filled] = 0
        result.append(image[::-1])
    return np.hstack(result)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    rows = []
    for path in sys.argv[2:]:
        sliced = layers(path)
        print(f"{path}: {len(sliced)} layers, {sliced[-1][0]:g} mm tall, reaches {overreach(sliced):.3f} mm past the faces")
        rows.append(views(sliced))
    gray = np.vstack(rows)
    color = np.dstack([gray * c for c in (110, 190, 255)]).clip(0, 255).astype("uint8")
    Image.fromarray(color).save(sys.argv[1])


if __name__ == "__main__":
    main()
