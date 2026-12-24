#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The Hangul glyphs the app can draw, and the pixel sizes it keeps them at.

One bin per pixel size under assets/fonts/cjk/hangul/, shared by every weight:
the 2,350 syllables of KS X 1001 plus the compatibility jamo. The syllables
outside that set are rare and draw as boxes.

The sizes are those the text styles that show user text reach on a tier. A face
at any other size takes the nearest bin below it, then above
(CjkFontManager), so a pruned package never draws boxes for it.

Consumers: regen_text_fonts.sh (what to bake), check_cjk_font_coverage.py (what
the bake must cover) and platform_manifest.py prune-assets (which sizes a
package keeps).
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import cjk_filename_fonts

# Every text style but font_display and font_jog_key, which show numbers and
# axis names.
TEXT_FONT_TOKENS = ('font_heading', 'font_body', 'font_body_bold', 'font_small', 'font_xs',
                    'font_xl', 'font_chip_material', 'font_callout_compact')

BIN_DIR = Path('assets') / 'fonts' / 'cjk' / 'hangul'


def bin_name(px: int) -> str:
    return f'noto_sans_hangul_{px}.bin'


def codepoints() -> set[int]:
    """KS X 1001 syllables and the compatibility jamo."""
    # A syllable of KS X 1001 is two bytes in EUC-KR; Python spells the others
    # as a longer jamo sequence.
    syllables = {cp for cp in range(0xAC00, 0xD7A4) if len(chr(cp).encode('euc_kr')) == 2}
    return syllables | set(range(0x3131, 0x318F))


def sizes_by_tier(root: Path = cjk_filename_fonts.REPO_ROOT,
                  max_font_tier: int = cjk_filename_fonts.MAX_FONT_TIER) -> dict[str, list[int]]:
    return cjk_filename_fonts.sizes_by_tier(root, max_font_tier, TEXT_FONT_TOKENS)


def all_sizes(root: Path = cjk_filename_fonts.REPO_ROOT) -> list[int]:
    return sorted({px for sizes in sizes_by_tier(root).values() for px in sizes})


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', default=str(cjk_filename_fonts.REPO_ROOT), help='repository root')
    what = parser.add_mutually_exclusive_group(required=True)
    what.add_argument('--codepoints', action='store_true',
                      help='the codepoints to bake, one 0xXXXX per line')
    what.add_argument('--sizes', action='store_true',
                      help='every pixel size to bake, space-separated')
    args = parser.parse_args()
    try:
        if args.codepoints:
            for cp in sorted(codepoints()):
                print(f'0x{cp:04x}')
        else:
            print(' '.join(str(px) for px in all_sizes(Path(args.root))))
    except (OSError, cjk_filename_fonts.FilenameFontError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
