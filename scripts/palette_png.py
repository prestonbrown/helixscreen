#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Shrink shipped PNG art to a 256-color palette, in place.

Colors are picked (k-means) and dithered (Floyd-Steinberg) in premultiplied RGBA, the
space the blend happens in: a palette picked on plain RGBA leaves visible blotches in
half-transparent parts such as an enclosure's glass. A file that already has a palette,
or that would not get smaller, is left alone, and so is a picture with a live-filament
mask: printer_filament_mask.py reads its shading, and dithering puts holes in the mask. Needs Pillow and numpy (the repo's .venv).

    scripts/palette_png.py assets/images/printers/my-printer.png
"""

import io
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np
from PIL import Image

from trim_printer_images import ALPHA_FLOOR, REPO_ROOT

MASKS_DIR = REPO_ROOT / "assets" / "images" / "printer_filament"
COLORS = 256
KMEANS_ROUNDS = 24
DITHER_STRENGTH = 0.9  # below 1, so error does not build up into noise on flat areas


def nearest(points, colors):
    """Index of the closest color for every point, in chunks that keep memory flat."""
    norms = (colors * colors).sum(1)
    chunks = (points[i:i + 65536] for i in range(0, len(points), 65536))
    return np.concatenate([np.argmin(norms - 2 * c @ colors.T, axis=1) for c in chunks])


def pick_colors(pixels, count):
    """Up to @p count colors for the pixels: median-cut boxes refined by k-means."""
    points, uses = np.unique(np.round(pixels).astype(np.uint8), axis=0, return_counts=True)
    points = points.astype(np.float32)
    if len(points) <= count:
        return points
    weight = np.sqrt(uses)  # a small red screw keeps a say against a large gray panel

    def spread(box):
        w = weight[box][:, None]
        mean = (points[box] * w).sum(0) / w.sum()
        return ((points[box] - mean) ** 2 * w).sum(0)

    boxes = [np.arange(len(points))]
    spreads = [spread(boxes[0])]
    while len(boxes) < count:
        worst = max(range(len(boxes)), key=lambda i: spreads[i].max())
        box, axis = boxes[worst], int(spreads[worst].argmax())
        values = points[box, axis]
        order = np.argsort(values, kind="stable")
        mean = (values * weight[box]).sum() / weight[box].sum()
        cut = int(np.clip((values <= mean).sum(), 1, len(box) - 1))
        boxes[worst] = box[order[:cut]]
        boxes.append(box[order[cut:]])
        spreads[worst] = spread(boxes[worst])
        spreads.append(spread(boxes[-1]))

    colors = np.stack([np.average(points[b], axis=0, weights=weight[b]) for b in boxes]).astype(np.float32)
    for _ in range(KMEANS_ROUNDS):
        label = nearest(points, colors)
        total = np.bincount(label, weight, len(colors))
        used = total > 0
        for channel in range(4):
            sums = np.bincount(label, points[:, channel] * weight, len(colors))
            colors[used, channel] = sums[used] / total[used]
    return colors


def dither(image, colors):
    """Floyd-Steinberg labels, one diagonal at a time: pixels with equal x + 2y never
    feed each other, so each diagonal is a single vector step."""
    height, width, _ = image.shape
    work = np.zeros((height + 1, width + 2, 4), np.float32)
    work[:height, 1:width + 1] = image
    labels = np.zeros((height, width), np.uint8)
    norms = (colors * colors).sum(1)
    for d in range(width + 2 * height - 2):
        y = np.arange(max(0, (d - width + 2) // 2), min(height - 1, d // 2) + 1)
        x = d - 2 * y
        value = np.clip(work[y, x + 1], 0, 255)
        label = np.argmin(norms - 2 * value @ colors.T, axis=1)
        labels[y, x] = label
        error = (value - colors[label]) * DITHER_STRENGTH
        error[image[y, x, 3] == 0] = 0
        for dy, dx, share in ((0, 1, 7 / 16), (1, -1, 3 / 16), (1, 0, 5 / 16), (1, 1, 1 / 16)):
            work[y + dy, x + 1 + dx] += error * share
    return labels


def to_palette(image):
    """The image as a mode P picture with per-color alpha."""
    rgba = np.asarray(image.convert("RGBA")).astype(np.float32)
    alpha = rgba[..., 3:]
    premultiplied = np.concatenate([rgba[..., :3] * alpha / 255, alpha], axis=2)
    clear = alpha[..., 0] == 0
    # Color 0 is reserved for fully transparent pixels, so an empty corner stays empty.
    colors = np.vstack([np.zeros((1, 4), np.float32),
                        pick_colors(premultiplied[~clear], COLORS - 1)])
    labels = dither(premultiplied, colors)
    labels[clear] = 0

    opacity = np.clip(np.round(colors[:, 3]), 0, 255).astype(np.uint8)
    # trim_printer_images.py crops to the pixels above ALPHA_FLOOR: none may cross it.
    for visible in (True, False):
        allowed = np.flatnonzero((opacity > ALPHA_FLOOR) == visible)
        crossed = ((alpha[..., 0] > ALPHA_FLOOR) == visible) & ((opacity[labels] > ALPHA_FLOOR) != visible)
        if crossed.any() and len(allowed):
            labels[crossed] = allowed[nearest(premultiplied[crossed], colors[allowed])]
    rgb = colors[:, :3] * 255 / np.maximum(colors[:, 3:], 1e-6)
    rgb = np.where(opacity[:, None] > 0, np.clip(np.round(rgb), 0, 255), 0).astype(np.uint8)
    out = Image.frombytes("P", (labels.shape[1], labels.shape[0]), labels.tobytes())
    out.putpalette(rgb.tobytes())
    return out, opacity.tobytes()


def limit_colors(image):
    """The image with at most 256 distinct colors, still RGBA."""
    palette, opacity = to_palette(image)
    palette.info["transparency"] = opacity
    return palette.convert("RGBA")


def shrink(path):
    """Rewrite one file if that makes it smaller. Returns (path, old size, new size)."""
    before = path.stat().st_size
    if (MASKS_DIR / path.name).exists():
        return path, before, before
    with Image.open(path) as image:
        if image.mode == "P":
            return path, before, before
        palette, opacity = to_palette(image)
    data = io.BytesIO()
    palette.save(data, "PNG", optimize=True, transparency=opacity)
    if data.tell() >= before:
        return path, before, before
    path.write_bytes(data.getvalue())
    return path, before, data.tell()


def main():
    paths = [Path(a) for a in sys.argv[1:]]
    if not paths:
        sys.exit(__doc__)
    with ProcessPoolExecutor(6) as pool:
        results = list(pool.map(shrink, paths))
    for path, before, after in results:
        print(f"{path}: {before // 1024} KB" + (f" -> {after // 1024} KB" if after < before else ", left alone"))
    print(f"total {sum(r[1] for r in results) / 1e6:.2f} MB -> {sum(r[2] for r in results) / 1e6:.2f} MB")


if __name__ == "__main__":
    main()
