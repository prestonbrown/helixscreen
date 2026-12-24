#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Bake assets/fonts/cjk/hangul/: one bin per pixel size, shared by every weight,
# of the codepoints and sizes translations/hangul_fonts.py names. The output
# depends only on those, the source font and lv_font_conv, so running it again
# leaves the bins byte-identical. regen_text_fonts.sh calls it.

set -e
cd "$(dirname "$0")/.."
export PATH="$PWD/node_modules/.bin:$PATH"

FONT=assets/fonts/NotoSansCJKsc-Regular.otf
URL="https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf"
OUT=assets/fonts/cjk/hangul

if [ ! -f "$FONT" ]; then
    echo "Downloading ${FONT##*/}..."
    curl -fSL --progress-bar -o "$FONT" "$URL"
fi

CODEPOINTS="$(python3 scripts/translations/hangul_fonts.py --codepoints)" || exit 1
RANGE="$(printf '%s' "$CODEPOINTS" | paste -sd, -)"
SIZES="$(python3 scripts/translations/hangul_fonts.py --sizes)" || exit 1

mkdir -p "$OUT"
rm -f "$OUT"/*.bin
for SIZE in $SIZES; do
    echo "    Generating noto_sans_hangul_${SIZE}.bin"
    lv_font_conv \
        --font "$FONT" --size "$SIZE" --range "$RANGE" \
        --bpp 4 --format bin \
        -o "$OUT/noto_sans_hangul_${SIZE}.bin"
done
