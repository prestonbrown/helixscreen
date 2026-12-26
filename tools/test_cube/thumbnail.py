# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy", "pillow", "pyvista", "trimesh"]
# ///
"""Draws the cube as the G-code thumbnail block the app puts into the print file.

uv run tools/test_cube/thumbnail.py cube.stl out.gcode.gz
"""

import base64
import gzip
import io
import sys

import numpy as np
import pyvista
from PIL import Image

SIZES = (300, 48)
COLORS = 200
COLOR = "#3ba9ee"


def render(stl):
    plotter = pyvista.Plotter(off_screen=True, window_size=(1200, 1200), lighting="none")
    plotter.add_mesh(pyvista.read(stl), color=COLOR, ambient=0.34, diffuse=0.72, specular=0.1)
    center = np.array([12.5, 12.5, 12.0])
    view = np.array([-0.75, -1.5, 1.25])
    view /= np.linalg.norm(view)
    right = np.array([-view[1], view[0], 0]) / np.hypot(view[0], view[1])
    plotter.camera_position = [tuple(center + view * 92), tuple(center), (0, 0, 1)]
    plotter.camera.view_angle = 26
    for direction, power in ((view * 0.6 - right + [0, 0, 1.2], 1.0), (view + right * 1.3, 0.45)):
        plotter.add_light(pyvista.Light(position=tuple(center + direction * 70), focal_point=tuple(center),
                                        intensity=power))
    image = Image.fromarray(plotter.screenshot(transparent_background=True, return_img=True))
    return image.crop(image.getbbox())


def block(image, size):
    image = image.copy()
    image.thumbnail((size - 4, size - 4), Image.LANCZOS)
    square = Image.new("RGBA", (size, size))
    square.paste(image, ((size - image.width) // 2, (size - image.height) // 2))
    data = io.BytesIO()
    square.quantize(COLORS, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE).save(data, "PNG", optimize=True)
    text = base64.b64encode(data.getvalue()).decode()
    lines = [f"; thumbnail begin {size}x{size} {len(text)}"]
    lines += [f"; {text[i:i + 78]}" for i in range(0, len(text), 78)]
    return lines + ["; thumbnail end", ";"]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    image = render(sys.argv[1])
    lines = [line for size in SIZES for line in block(image, size)]
    with open(sys.argv[2], "wb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as out:
        out.write(("\n".join(lines) + "\n").encode("ascii"))


if __name__ == "__main__":
    main()
