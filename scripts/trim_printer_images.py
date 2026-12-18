#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Crop assets/images/printers/*.png to their visible content.

Each image is cut to the bounding box of pixels with alpha > ALPHA_FLOOR plus
MARGIN px, with no aspect normalization: every transparent column is width the
home widget's contain-fit spends on nothing, and narrows the band its callout
chips need. regions.json is rewritten for every cropped image (new size, every
normalized point remapped to the same content pixel), so tags survive a crop.
A picture with a live-filament mask has its spec moved by the crop and its mask
rebuilt (scripts/printer_filament_mask.py), all in memory first: a mask that
cannot be rebuilt (no spec, a hand-made or invalid one) stops the run before any
file is written.

Idempotent. Needs Pillow; a crop of a picture with a mask also needs numpy (the
repo's .venv has both).

    scripts/trim_printer_images.py             # crop in place
    scripts/trim_printer_images.py --dry-run   # report what would change
    scripts/trim_printer_images.py --check     # exit 1 if any image needs a crop
"""

import argparse
import json
import sys
from pathlib import Path

from PIL import Image

REPO_ROOT = Path(__file__).resolve().parent.parent
IMAGES_DIR = REPO_ROOT / "assets" / "images" / "printers"
REGIONS = IMAGES_DIR / "regions.json"

ALPHA_FLOOR = 8
MARGIN = 2


def crop_box(im: Image.Image) -> tuple[int, int, int, int]:
    """Content bbox plus MARGIN, clamped to the image. The full image when there
    is no alpha channel or nothing visible."""
    if "A" not in im.getbands() and "transparency" not in im.info:
        return (0, 0, im.width, im.height)
    alpha = im.convert("RGBA").getchannel("A").point(lambda a: 255 if a > ALPHA_FLOOR else 0)
    bbox = alpha.getbbox()
    if bbox is None:
        return (0, 0, im.width, im.height)
    x0, y0, x1, y1 = bbox
    return (max(0, x0 - MARGIN), max(0, y0 - MARGIN),
            min(im.width, x1 + MARGIN), min(im.height, y1 + MARGIN))


def remap_point(pt, old_size, box):
    """A normalized point over the old image, renormalized over the crop box."""
    x0, y0, x1, y1 = box
    return [round((pt[0] * old_size[0] - x0) / (x1 - x0), 3),
            round((pt[1] * old_size[1] - y0) / (y1 - y0), 3)]


def remap_entry(entry: dict, box) -> dict:
    old_size = entry["size"]
    out = {}
    for key, val in entry.items():
        if key == "size":
            out[key] = [box[2] - box[0], box[3] - box[1]]
        elif val and isinstance(val[0], list):
            out[key] = [remap_point(p, old_size, box) for p in val]
        else:
            out[key] = remap_point(val, old_size, box)
    return out


def write_regions(regions: dict) -> None:
    # One entry per line, matching the tagger tool's output.
    lines = [f"  {json.dumps(k)}: {json.dumps(v)}" for k, v in regions.items()]
    REGIONS.write_text("{\n" + ",\n".join(lines) + "\n}\n")


def plan_masks(crops):
    """(blockers, planned) for a batch of crops, before any file is written.

    planned maps each masked picture's stem to its moved spec and the mask rebuilt
    from it against the cropped picture, in memory. A blocker names a mask that
    cannot follow its crop: no spec, a hand-made one, or one the tool refuses.
    """
    # Imported only when a crop is due: --check runs at commit and needs Pillow alone.
    import numpy as np
    import printer_filament_mask as tool

    blockers, planned = [], {}
    for path, im, box in crops:
        stem = path.stem
        if not (tool.MASK_DIR / f"{stem}.png").exists():
            continue
        spec_path = tool.spec_for(stem)
        if spec_path is None:
            blockers.append(f"{stem}: its filament mask has no spec in {tool.SPEC_DIR}")
            continue
        try:
            spec = tool.load_spec(spec_path)
            if not tool.is_generated(spec):
                blockers.append(f"{stem}: its filament mask is hand-made; re-author it for the new crop")
                continue
            moved = tool.translate_spec(spec, box[0], box[1])
            mask = tool.build(moved, np.array(im.crop(box).convert("RGBA")))
        except (ValueError, KeyError, TypeError, OSError) as err:
            blockers.append(f"{stem}: its filament mask cannot be rebuilt: {err}")
            continue
        planned[stem] = (spec_path, moved, mask)
    return blockers, planned


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="report, change nothing")
    mode.add_argument("--check", action="store_true", help="exit 1 if any image needs a crop")
    args = ap.parse_args()

    regions = json.loads(REGIONS.read_text())
    crops = []
    for path in sorted(IMAGES_DIR.glob("*.png")):
        im = Image.open(path)
        im.load()
        box = crop_box(im)
        if box == (0, 0, im.width, im.height):
            continue
        new_w, new_h = box[2] - box[0], box[3] - box[1]
        crops.append((path, im, box))
        print(f"{path.name}: {im.width}x{im.height} -> {new_w}x{new_h}")
    untrimmed = [path.name for path, _, _ in crops]

    if crops and not (args.dry_run or args.check):
        blockers, planned = plan_masks(crops)
        if blockers:
            for reason in blockers:
                print(f"FAIL: {reason}", file=sys.stderr)
            print("Nothing was cropped.", file=sys.stderr)
            return 1
        import printer_filament_mask as tool

        saved = False
        try:
            for path, im, box in crops:
                info = {k: im.info[k] for k in ("transparency", "icc_profile", "dpi") if k in im.info}
                im.crop(box).save(path, "PNG", optimize=True, **info)
                saved = True
                if path.stem in regions:
                    regions[path.stem] = remap_entry(regions[path.stem], box)
                if path.stem in planned:
                    spec_path, moved, mask = planned[path.stem]
                    tool.write_spec(spec_path, moved)
                    tool.write_mask(path.stem, mask)
        finally:
            # Whatever was cropped keeps regions.json in step, even when a later write fails.
            if saved:
                write_regions(regions)

    if args.check:
        if untrimmed:
            print(f"FAIL: {len(untrimmed)} printer image(s) carry transparent margin; "
                  "run scripts/trim_printer_images.py", file=sys.stderr)
            return 1
        return 0
    print(f"{len(untrimmed)} image(s) {'to crop' if args.dry_run else 'cropped'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
