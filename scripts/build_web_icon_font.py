#!/usr/bin/env python3
# Copyright (C) 2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Build assets/web/setup/icons.ttf: the app's icon set as one small web font.

The Web Setup page draws widget tiles with the glyphs the screen shows. It gets
exactly the codepoints the LVGL faces carry (scripts/mdi_icon_codepoints.py):
the MDI ones subset from materialdesignicons-webfont.ttf and the custom block
from helix-custom-icons.ttf, merged into one face. Run by
scripts/regen_mdi_fonts.sh, which hands it the same ranges it gives lv_font_conv.

Needs fontTools (regen_mdi_fonts.sh keeps a pinned copy in a build-local venv).
"""

import argparse
import logging
import sys
import tempfile
from pathlib import Path

from fontTools import subset
from fontTools.merge import Merger
from fontTools.ttLib import TTFont

ROOT = Path(__file__).resolve().parent.parent
kEpoch1970 = 2082844800


def codepoints(range_arg):
    return sorted({int(cp, 16) for cp in range_arg.split(",") if cp.strip()})


def subset_font(src, cps, dest):
    options = subset.Options()
    options.hinting = False
    options.layout_features = []
    options.name_IDs = ["*"]
    options.notdef_outline = True
    options.recalc_timestamp = False
    font = TTFont(src, recalcTimestamp=False)
    sub = subset.Subsetter(options)
    sub.populate(unicodes=cps)
    sub.subset(font)
    # The merger needs every table one font has to be mergeable from the other.
    for tag in ("GSUB", "GPOS", "GDEF", "FFTM", "DSIG"):
        if tag in font:
            del font[tag]
    font.save(dest)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[1])
    ap.add_argument("--mdi-range", required=True, help="comma list of 0x codepoints")
    ap.add_argument("--custom-range", required=True, help="comma list of 0x codepoints")
    ap.add_argument("--mdi-font", default=str(ROOT / "assets/fonts/materialdesignicons-webfont.ttf"))
    ap.add_argument("--custom-font", default=str(ROOT / "assets/fonts/helix-custom-icons.ttf"))
    ap.add_argument("--out", default=str(ROOT / "assets/web/setup/icons.ttf"))
    args = ap.parse_args()
    # helix-custom-icons.ttf carries a zero head date, which fontTools warns about.
    logging.getLogger("fontTools").setLevel(logging.ERROR)

    mdi = codepoints(args.mdi_range)
    custom = codepoints(args.custom_range)
    with tempfile.TemporaryDirectory() as tmp:
        a = str(Path(tmp) / "mdi.ttf")
        b = str(Path(tmp) / "custom.ttf")
        subset_font(args.mdi_font, mdi, a)
        subset_font(args.custom_font, custom, b)
        merged = Merger().merge([a, b])
        # A fixed head date (1970-01-01, counted from 1904) keeps the file
        # byte-identical across regenerations.
        merged["head"].created = kEpoch1970
        merged["head"].modified = kEpoch1970
        merged.recalcTimestamp = False
        Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        merged.save(args.out, reorderTables=True)

    have = set()
    for table in TTFont(args.out)["cmap"].tables:
        have.update(table.cmap)
    missing = sorted(set(mdi + custom) - have)
    if missing:
        sys.exit("ERROR: icons.ttf lacks " + ", ".join(f"0x{cp:X}" for cp in missing))
    print(f"  {args.out}: {len(have)} glyphs, {Path(args.out).stat().st_size} bytes")


if __name__ == "__main__":
    main()
