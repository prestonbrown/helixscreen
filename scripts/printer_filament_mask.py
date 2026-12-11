#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Author a live-filament mask for a shipped printer picture from a spec.

  .venv/bin/python scripts/printer_filament_mask.py scripts/printer_filament_specs/<image>.json
  .venv/bin/python scripts/printer_filament_mask.py --all          # every spec
  .venv/bin/python scripts/printer_filament_mask.py SPEC --preview out.png

Reads the source picture named by the spec from assets/images/printers/ and writes
the mask to assets/images/printer_filament/<image>.png. The spec is also the mask's
sidecar (lane positions, reference points, provenance), kept here so it never ships.
The mask format and the spec format are in assets/images/printer_filament/README.md.

Each lane's region is its `include` shapes minus its `exclude` shapes, narrowed by an
optional `select` color rule. Lanes are listed front to back: a pixel two lanes claim
belongs to the earlier one. Shading is the photo's luminance, rescaled per lane to one
median and spread, so a black or white photographed spool shades like the others.
Labels are decided per output pixel by majority over a 4x4 supersample, so edges stay
hard; alpha is the winning lane's share of those samples.

Generated art is not evidence of lane positions: the spec's provenance says who
confirmed the mapping and how, and a new mask still needs a look against a photo.
"""
import argparse
import json
import re
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

REPO_ROOT = Path(__file__).resolve().parent.parent
SOURCE_DIR = REPO_ROOT / "assets" / "images" / "printers"
MASK_DIR = REPO_ROOT / "assets" / "images" / "printer_filament"
SPEC_DIR = REPO_ROOT / "scripts" / "printer_filament_specs"

# The runtime refuses a mask that labels more slots than its palette can hold.
MAX_LABEL = 16
SUPERSAMPLE = 4
DEFAULT_TIER_HEIGHT = 300
DEFAULT_SHADE = {"median": 190, "spread": 24, "max_gain": 3.0}


class SpecError(ValueError):
    pass


def shape_mask(shape, size):
    """Boolean (h, w) array for one shape in source-image pixels."""
    w, h = size
    canvas = Image.new("1", (w, h), 0)
    draw = ImageDraw.Draw(canvas)
    if "ellipse" in shape:
        cx, cy, rx, ry = shape["ellipse"]
        draw.ellipse([cx - rx, cy - ry, cx + rx, cy + ry], fill=1)
    elif "polygon" in shape:
        points = [tuple(p) for p in shape["polygon"]]
        if len(points) < 3:
            raise SpecError(f"polygon needs at least 3 points: {shape}")
        draw.polygon(points, fill=1)
    elif "rect" in shape:
        x0, y0, x1, y1 = shape["rect"]
        draw.rectangle([x0, y0, x1, y1], fill=1)
    else:
        raise SpecError(f"unknown shape (ellipse, polygon or rect): {shape}")
    return np.array(canvas, dtype=bool)


def region(spec, size):
    """include minus exclude; an empty or missing include is an empty region."""
    w, h = size
    area = np.zeros((h, w), dtype=bool)
    for shape in spec.get("include", []):
        area |= shape_mask(shape, size)
    for shape in spec.get("exclude", []):
        area &= ~shape_mask(shape, size)
    return area


def hsv_luma(rgba):
    """(hue degrees, saturation 0-1, value 0-1, Rec.601 luma 0-255) per pixel."""
    rgb = rgba[..., :3].astype(np.float32) / 255.0
    mx = rgb.max(axis=-1)
    mn = rgb.min(axis=-1)
    delta = mx - mn
    sat = np.where(mx > 0, delta / np.maximum(mx, 1e-6), 0.0)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    safe = np.maximum(delta, 1e-6)
    hue = np.where(
        mx == r, ((g - b) / safe) % 6, np.where(mx == g, (b - r) / safe + 2, (r - g) / safe + 4)
    )
    hue = np.where(delta > 0, hue * 60.0, 0.0)
    luma = rgba[..., 0] * 0.299 + rgba[..., 1] * 0.587 + rgba[..., 2] * 0.114
    return hue, sat, mx, luma


def selected(rule, rgba, hsv):
    """Pixels of the photo that pass a lane's color rule (all conditions must hold)."""
    hue, sat, _value, luma = hsv
    keep = rgba[..., 3] >= 128
    known = {"min_saturation", "max_saturation", "luminance", "hue"}
    unknown = set(rule) - known
    if unknown:
        raise SpecError(f"unknown select keys {sorted(unknown)}; known: {sorted(known)}")
    if "min_saturation" in rule:
        keep &= sat >= rule["min_saturation"]
    if "max_saturation" in rule:
        keep &= sat <= rule["max_saturation"]
    if "luminance" in rule:
        lo, hi = rule["luminance"]
        keep &= (luma >= lo) & (luma <= hi)
    if "hue" in rule:
        lo, hi = rule["hue"]
        keep &= (hue >= lo) & (hue <= hi) if lo <= hi else (hue >= lo) | (hue <= hi)
    return keep


def neutral_shading(luma, area, shade):
    """Luminance rescaled to the shared median and spread inside one lane."""
    values = luma[area]
    if values.size == 0:
        return np.zeros_like(luma)
    med = float(np.median(values))
    q1, q3 = np.percentile(values, [25, 75])
    sigma = max((q3 - q1) / 1.349, 1.0)
    gain = min(shade["spread"] / sigma, shade["max_gain"])
    return np.clip(shade["median"] + (luma - med) * gain, 1, 255)


def tier_size(source_size, tier_height):
    sw, sh = source_size
    th = min(tier_height, sh)
    return max(1, round(sw * th / sh)), th


def supersample_index(source_size, out_size):
    """Source row/column of each of the SUPERSAMPLE^2 samples of every output pixel."""
    sw, sh = source_size
    tw, th = out_size
    offsets = (np.arange(SUPERSAMPLE) + 0.5) / SUPERSAMPLE
    xs = np.minimum(((np.arange(tw)[:, None] + offsets[None, :]) * sw / tw).astype(int), sw - 1)
    ys = np.minimum(((np.arange(th)[:, None] + offsets[None, :]) * sh / th).astype(int), sh - 1)
    # (th, tw, S*S) grids of source coordinates
    yy = np.broadcast_to(ys[:, None, :, None], (th, tw, SUPERSAMPLE, SUPERSAMPLE))
    xx = np.broadcast_to(xs[None, :, None, :], (th, tw, SUPERSAMPLE, SUPERSAMPLE))
    return yy.reshape(th, tw, -1), xx.reshape(th, tw, -1)


def build(spec, source_rgba):
    """The RGBA mask array for a spec and its source picture."""
    sh, sw = source_rgba.shape[:2]
    size = (sw, sh)
    shade = {**DEFAULT_SHADE, **spec.get("shade", {})}
    hsv = hsv_luma(source_rgba)
    labels = np.zeros((sh, sw), dtype=np.uint8)
    shading = np.zeros((sh, sw), dtype=np.float32)
    silhouettes = np.zeros((sh, sw), dtype=np.uint8)
    claimed = np.zeros((sh, sw), dtype=bool)
    seen = set()
    for lane in spec["lanes"]:
        label = lane["label"]
        if not 1 <= label <= MAX_LABEL:
            raise SpecError(f"label {label} outside 1..{MAX_LABEL}")
        if label in seen:
            raise SpecError(f"label {label} listed twice")
        seen.add(label)
        if "winding" not in lane:
            raise SpecError(f"lane {label} has no winding shapes: a hand-made mask is not built")
        winding = lane["winding"]
        area = region(winding, size)
        if "select" in winding:
            area &= selected(winding["select"], source_rgba, hsv)
        area &= ~claimed
        if not area.any():
            raise SpecError(f"lane {label} selects no pixels")
        lane_shade = neutral_shading(hsv[3], area, shade)
        labels[area] = label
        shading[area] = lane_shade[area]
        claimed |= area
        if "silhouette" in lane:
            outline = region(lane["silhouette"], size) & (source_rgba[..., 3] > 0)
            # A front lane's winding is never removed with a rear lane's spool.
            outline &= (labels == 0) | (labels == label)
            silhouettes[outline & (silhouettes == 0)] = label

    out_w, out_h = tier_size(size, spec.get("tier_height", DEFAULT_TIER_HEIGHT))
    yy, xx = supersample_index(size, (out_w, out_h))
    samples = labels[yy, xx]
    sample_shade = shading[yy, xx]
    samples_b = silhouettes[yy, xx]
    count = samples.shape[-1]

    out = np.zeros((out_h, out_w, 4), dtype=np.uint8)
    best = np.zeros((out_h, out_w), dtype=np.int32)
    best_label = np.zeros((out_h, out_w), dtype=np.uint8)
    for label in sorted(seen):
        hits = (samples == label).sum(axis=-1)
        better = hits > best
        best = np.where(better, hits, best)
        best_label = np.where(better, label, best_label)
    # A pixel needs a quarter of its samples to carry a label at all: stray
    # selector speckle then vanishes instead of becoming an isolated dot.
    covered = best * 4 >= count
    mine = samples == best_label[..., None]
    mean_shade = np.where(
        best > 0, (sample_shade * mine).sum(axis=-1) / np.maximum(best, 1), 0
    )
    out[..., 0] = np.where(covered, best_label, 0)
    out[..., 1] = np.where(covered, np.clip(np.rint(mean_shade), 1, 255), 0)
    out[..., 3] = np.where(covered, np.rint(best * 255 / count), 0)
    for label in sorted(seen):
        majority = (samples_b == label).sum(axis=-1) * 2 >= count
        free = (out[..., 0] == 0) | (out[..., 0] == label)
        out[..., 2] = np.where(majority & free & (out[..., 2] == 0), label, out[..., 2])
    return out


def preview(source_rgba, mask, palette=None):
    """The source recolored the way the runtime does it, for a human check."""
    palette = palette or {
        1: (230, 40, 40), 2: (40, 180, 60), 3: (60, 90, 230), 4: (240, 200, 30),
        5: (200, 60, 200), 6: (40, 200, 200), 7: (250, 140, 20), 8: (240, 240, 240),
    }
    sh, sw = source_rgba.shape[:2]
    mh, mw = mask.shape[:2]
    my = (np.arange(sh) * mh // sh)[:, None]
    mx = (np.arange(sw) * mw // sw)[None, :]
    m = mask[my, mx]
    out = source_rgba.astype(np.float32).copy()
    for label, color in palette.items():
        sel = m[..., 0] == label
        cov = m[..., 3][sel].astype(np.float32)[:, None] / 255.0
        target = np.array(color, dtype=np.float32)[None, :] * m[..., 1][sel][:, None] / 255.0
        out[..., :3][sel] = target * cov + out[..., :3][sel] * (1 - cov)
    img = Image.fromarray(np.clip(out, 0, 255).astype(np.uint8), "RGBA")
    canvas = Image.new("RGBA", img.size, (255, 255, 255, 255))
    canvas.alpha_composite(img)
    return canvas


def spec_for(image_stem):
    """The spec (and sidecar) of a picture's mask, or None when it has no mask."""
    path = SPEC_DIR / f"{image_stem}.json"
    return path if path.exists() else None


def is_generated(spec):
    """True when the spec has shapes to build its mask from; False for a hand-made mask's sidecar."""
    return all("winding" in lane for lane in spec["lanes"])


def _moved(point, dx, dy):
    return [point[0] - dx, point[1] - dy]


def _moved_shape(shape, dx, dy):
    if "rect" in shape:
        x0, y0, x1, y1 = shape["rect"]
        return {**shape, "rect": [x0 - dx, y0 - dy, x1 - dx, y1 - dy]}
    if "ellipse" in shape:
        cx, cy, rx, ry = shape["ellipse"]
        return {**shape, "ellipse": [cx - dx, cy - dy, rx, ry]}
    if "polygon" in shape:
        return {**shape, "polygon": [_moved(p, dx, dy) for p in shape["polygon"]]}
    raise SpecError(f"unknown shape (ellipse, polygon or rect): {shape}")


def _moved_region(area, dx, dy):
    out = dict(area)
    for key in ("include", "exclude"):
        if key in area:
            out[key] = [_moved_shape(shape, dx, dy) for shape in area[key]]
    return out


def translate_spec(spec, dx, dy):
    """The spec for its picture cropped by (dx, dy) at the top left: every source-pixel
    coordinate moves, sizes do not."""
    out = dict(spec)
    out["hardware_points"] = [_moved(p, dx, dy) for p in spec.get("hardware_points", [])]
    lanes = []
    for lane in spec["lanes"]:
        moved = dict(lane)
        moved["point"] = _moved(lane["point"], dx, dy)
        if "silhouette_point" in lane:
            moved["silhouette_point"] = _moved(lane["silhouette_point"], dx, dy)
        for key in ("winding", "silhouette"):
            if key in lane:
                moved[key] = _moved_region(lane[key], dx, dy)
        lanes.append(moved)
    out["lanes"] = lanes
    return out


def write_spec(path, spec):
    """Indented JSON with every list of numbers kept on one line."""
    text = json.dumps(spec, indent=2)
    text = re.sub(r"\[\s*(-?\d+(?:\.\d+)?(?:,\s*-?\d+(?:\.\d+)?)*)\s*\]",
                  lambda m: "[" + ", ".join(v.strip() for v in m.group(1).split(",")) + "]", text)
    path.write_text(text + "\n")


def load_spec(spec_path):
    """A spec, refused when it lacks a required field or is not named after its picture."""
    spec = json.loads(Path(spec_path).read_text())
    for key in ("source", "lanes", "provenance"):
        if key not in spec:
            raise SpecError(f"{spec_path}: missing '{key}'")
    # The trimmer and the tests find a picture's spec by its name, and the mask is
    # named after the source: a mismatch would rebuild some other picture's mask.
    if Path(spec["source"]).stem != Path(spec_path).stem:
        raise SpecError(f"{spec_path}: names source '{spec['source']}'; a spec is named after its picture")
    return spec


def write_mask(image_stem, mask):
    mask_path = MASK_DIR / f"{image_stem}.png"
    Image.fromarray(mask, "RGBA").save(mask_path, optimize=True)
    return mask_path


def generate(spec_path, preview_path=None):
    spec = load_spec(spec_path)
    with Image.open(SOURCE_DIR / spec["source"]) as img:
        source = np.array(img.convert("RGBA"))
    mask = build(spec, source)
    mask_path = write_mask(Path(spec["source"]).stem, mask)
    if preview_path:
        preview(source, mask).save(preview_path)
    medians = {
        int(l): int(np.median(mask[..., 1][(mask[..., 0] == l) & (mask[..., 3] == 255)]))
        for l in np.unique(mask[..., 0]) if l
    }
    print(f"{mask_path.name}: {mask.shape[1]}x{mask.shape[0]}, lane medians {medians}")
    return mask_path


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("specs", nargs="*", type=Path, help="spec JSON files")
    parser.add_argument("--all", action="store_true", help=f"every spec in {SPEC_DIR.relative_to(REPO_ROOT)}")
    parser.add_argument("--preview", type=Path, help="write a recolored preview PNG (one spec)")
    args = parser.parse_args(argv)
    specs = sorted(SPEC_DIR.glob("*.json")) if args.all else args.specs
    if not specs:
        parser.error("give a spec or --all")
    if args.preview and len(specs) != 1:
        parser.error("--preview takes exactly one spec")
    try:
        for spec in specs:
            generate(spec, args.preview)
    except SpecError as err:
        print(f"error: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
