#!/usr/bin/env python3
# Copyright (C) 2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Print the codepoints a TrueType font maps, one uppercase hex value per line.

validate_icon_fonts.sh checks the Web Setup icon font (assets/web/setup/icons.ttf)
against the icon list with it. Standard library only, so the check runs where
fontTools is not installed (CI, the commit hook): it reads the cmap table's
format 4 and format 12 subtables, the two an icon font carries.
"""

import struct
import sys


def cmap_codepoints(data):
    num_tables = struct.unpack_from(">H", data, 4)[0]
    cmap_offset = None
    for i in range(num_tables):
        tag, _, offset, _ = struct.unpack_from(">4sIII", data, 12 + 16 * i)
        if tag == b"cmap":
            cmap_offset = offset
    if cmap_offset is None:
        raise ValueError("no cmap table")

    found = set()
    count = struct.unpack_from(">H", data, cmap_offset + 2)[0]
    for i in range(count):
        _, _, sub = struct.unpack_from(">HHI", data, cmap_offset + 4 + 8 * i)
        base = cmap_offset + sub
        fmt = struct.unpack_from(">H", data, base)[0]
        if fmt == 4:
            seg_x2 = struct.unpack_from(">H", data, base + 6)[0]
            ends = base + 14
            starts = ends + seg_x2 + 2
            deltas = starts + seg_x2
            ranges = deltas + seg_x2
            for s in range(seg_x2 // 2):
                end = struct.unpack_from(">H", data, ends + 2 * s)[0]
                start = struct.unpack_from(">H", data, starts + 2 * s)[0]
                delta = struct.unpack_from(">h", data, deltas + 2 * s)[0]
                range_off = struct.unpack_from(">H", data, ranges + 2 * s)[0]
                for cp in range(start, end + 1):
                    if cp == 0xFFFF:
                        continue
                    if range_off == 0:
                        glyph = (cp + delta) & 0xFFFF
                    else:
                        at = ranges + 2 * s + range_off + 2 * (cp - start)
                        glyph = struct.unpack_from(">H", data, at)[0]
                        glyph = (glyph + delta) & 0xFFFF if glyph else 0
                    if glyph:
                        found.add(cp)
        elif fmt == 12:
            groups = struct.unpack_from(">I", data, base + 12)[0]
            for g in range(groups):
                start, end, glyph = struct.unpack_from(">III", data, base + 16 + 12 * g)
                for k, cp in enumerate(range(start, end + 1)):
                    if glyph + k:
                        found.add(cp)
    return found


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: font_cmap_codepoints.py FONT.ttf")
    with open(sys.argv[1], "rb") as f:
        data = f.read()
    for cp in sorted(cmap_codepoints(data)):
        print(f"{cp:X}")


if __name__ == "__main__":
    main()
