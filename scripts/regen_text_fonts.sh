#!/bin/bash
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Regenerate Noto Sans text fonts for LVGL
#
# This script generates LVGL font files for UI text rendering.
# Includes:
# - Latin (ASCII, Western European, Central European)
# - Cyrillic (Russian, Ukrainian, etc.)
# - CJK wizard subset (20 codepoints compiled into .c fonts)
# - CJK runtime (Chinese, Japanese and Korean translation glyphs as .bin files)
# - Filename glyphs (hanzi and kana) and Hangul (.bin files, loaded on demand)
#
# Source fonts:
# - assets/fonts/NotoSans-*.ttf (Latin/Cyrillic)
# - assets/fonts/NotoSansCJKsc-Regular.otf (Chinese)
# - assets/fonts/NotoSansCJKjp-Regular.otf (Japanese)

set -e
cd "$(dirname "$0")/.."

# Add node_modules/.bin to PATH for lv_font_conv
export PATH="$PWD/node_modules/.bin:$PATH"

# Font source files
FONT_REGULAR=assets/fonts/NotoSans-Regular.ttf
FONT_LIGHT=assets/fonts/NotoSans-Light.ttf
FONT_BOLD=assets/fonts/NotoSans-Bold.ttf
FONT_CJK_SC=assets/fonts/NotoSansCJKsc-Regular.otf
FONT_CJK_JP=assets/fonts/NotoSansCJKjp-Regular.otf

# Check Latin fonts exist
for FONT in "$FONT_REGULAR" "$FONT_LIGHT" "$FONT_BOLD"; do
    if [ ! -f "$FONT" ]; then
        echo "ERROR: Font not found: $FONT"
        echo "Download Noto Sans from: https://fonts.google.com/noto/specimen/Noto+Sans"
        exit 1
    fi
done

# CJK font download URLs (Google Noto CJK releases)
CJK_SC_URL="https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf"
CJK_JP_URL="https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/Japanese/NotoSansCJKjp-Regular.otf"

# Auto-download CJK fonts if missing
download_cjk_font() {
    local url="$1"
    local dest="$2"
    local name
    name=$(basename "$dest")

    if [ -f "$dest" ]; then
        return 0
    fi

    echo "Downloading $name..."
    if command -v curl >/dev/null 2>&1; then
        curl -fSL --progress-bar -o "$dest" "$url"
    elif command -v wget >/dev/null 2>&1; then
        wget -q --show-progress -O "$dest" "$url"
    else
        echo "ERROR: Neither curl nor wget found - cannot download $name"
        return 1
    fi

    if [ ! -f "$dest" ] || [ ! -s "$dest" ]; then
        echo "ERROR: Download failed for $name"
        rm -f "$dest"
        return 1
    fi

    echo "Downloaded $name ($(du -h "$dest" | cut -f1))"
}

if [ ! -f "$FONT_CJK_SC" ] || [ ! -f "$FONT_CJK_JP" ]; then
    echo "CJK fonts not found - downloading from GitHub notofonts/noto-cjk..."
    download_cjk_font "$CJK_SC_URL" "$FONT_CJK_SC" || { echo "ERROR: Failed to download CJK SC font. CJK support is REQUIRED."; exit 1; }
    download_cjk_font "$CJK_JP_URL" "$FONT_CJK_JP" || { echo "ERROR: Failed to download CJK JP font. CJK support is REQUIRED."; exit 1; }
fi

echo "CJK fonts found - will include Chinese, Japanese and Korean support"

# Wizard welcome page CJK codepoints — always compiled into .c fonts.
# check_cjk_font_staleness.sh reads this line and fails if the language
# chooser shows a character missing from it.
# 欢迎！中文ようこそ！日本語 한국어 환영합니다
WIZARD_CJK="0x3046,0x3053,0x305d,0x3088,0x4e2d,0x6587,0x65e5,0x672c,0x6b22,0x8a9e,0x8fce,0xad6d,0xb2c8,0xb2e4,0xc5b4,0xc601,0xd55c,0xd569,0xd658,0xff01"

# Symbols Noto Sans lacks, taken from the CJK SC font in every size:
# U+2605 black star (the spool editor's "★ Favorites").
CJK_FALLBACK_SYMBOLS="0x2605"

# Unicode ranges for Latin/Cyrillic
UNICODE_RANGES=""
UNICODE_RANGES+="0x20-0x7F"      # Basic Latin (ASCII)
UNICODE_RANGES+=",0xA0-0xFF"     # Latin-1 Supplement (Western European)
UNICODE_RANGES+=",0x100-0x17F"   # Latin Extended-A (Central European)
UNICODE_RANGES+=",0x400-0x4FF"   # Cyrillic (Russian, Ukrainian, etc.)
UNICODE_RANGES+=",0x2013-0x2014" # En/Em dashes
UNICODE_RANGES+=",0x2018-0x201D" # Smart quotes
UNICODE_RANGES+=",0x2022"        # Bullet
UNICODE_RANGES+=",0x2026"        # Ellipsis
UNICODE_RANGES+=",0x20AC"        # Euro sign
UNICODE_RANGES+=",0x2122"        # Trademark
UNICODE_RANGES+=",0x215B-0x215E" # Eighth fractions (belt tuning turns)

# Extract ALL CJK characters from translations, C++ sources, XML layouts and
# the printer database.
# scripts/translations/cjk_charset.py is the single extractor \u2014 the staleness
# gate compares its output against the manifest written below, so the bake and
# the gate cannot drift apart on what counts as "needed".
echo "Extracting CJK characters from translations, sources, XML and printer database..."
# The extractor decides what the bake needs. paste always exits 0, so a piped
# capture hides a failed scan: the bake below then skips on an empty set
# while the script still prints Done. Capture the scan alone so its exit
# status is the assignment's.
CJK_SCAN="$(python3 scripts/translations/cjk_charset.py)" || {
    echo "ERROR: cjk_charset.py failed - refusing to bake over stale fonts" >&2
    exit 1
}
ALL_CJKCHARS="$(printf '%s' "$CJK_SCAN" | paste -sd, -)"
if [ -n "$ALL_CJKCHARS" ]; then
    ALL_CJK_COUNT=$(echo "$ALL_CJKCHARS" | tr ',' '\n' | wc -l | tr -d ' ')
    echo "Found $ALL_CJK_COUNT unique CJK characters total"
else
    echo "WARNING: No CJK characters found in translations, sources, XML or printer database"
fi

# Runtime CJK = full extracted set (for .bin files)
RUNTIME_CJKCHARS="$ALL_CJKCHARS"
echo "Wizard CJK: 20 codepoints (compiled into .c fonts)"
if [ -n "$RUNTIME_CJKCHARS" ]; then
    RUNTIME_CJK_COUNT=$(echo "$RUNTIME_CJKCHARS" | tr ',' '\n' | wc -l | tr -d ' ')
    echo "Runtime CJK: $RUNTIME_CJK_COUNT codepoints (generated as .bin files)"
fi

# Font sizes
#
# The faces above 40 (and light above 26) exist only for the high-DPI UI scale
# factor, which multiplies the XXLarge tier's authored sizes rather than moving
# to another tier. At the 1.578x a ~405 DPI phone asks for, font_heading 40
# needs 64, font_body 32 needs ~48, and font_small light_26 needs ~40. Without
# these the layout would scale up while the type stayed put.
#
# They cost the printers nothing: FONTS_XXLARGE in mk/fonts.mk is where they are
# listed, and no printer platform in mk/cross.mk includes the xxlarge tier.
SIZES_REGULAR="8 10 11 12 14 16 18 20 24 26 28 32 36 40 48 64"
SIZES_LIGHT="10 11 12 14 16 18 20 26 32 40"
SIZES_BOLD="14 16 18 20 24 28 32 36 40 48 64"

echo ""
echo "Regenerating Noto Sans text fonts for LVGL..."

# Generate Regular weight
echo ""
echo "Regular weight:"
for SIZE in $SIZES_REGULAR; do
    OUTPUT="assets/fonts/noto_sans_${SIZE}.c"
    echo "  Generating noto_sans_${SIZE} -> $OUTPUT"

    lv_font_conv \
        --font "$FONT_REGULAR" --size "$SIZE" --range "$UNICODE_RANGES" \
        --font "$FONT_CJK_SC" --size "$SIZE" --range "$WIZARD_CJK,$CJK_FALLBACK_SYMBOLS" \
        --font "$FONT_CJK_JP" --size "$SIZE" --range "$WIZARD_CJK" \
        --bpp 4 --format lvgl \
        --no-compress \
        -o "$OUTPUT"
    # Strip const so CjkFontManager can set fallback pointers at runtime
    if [[ "$OSTYPE" == "darwin"* ]]; then
        sed -i '' 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
    else
        sed -i 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
    fi
done

# Generate Light weight
echo ""
echo "Light weight:"
for SIZE in $SIZES_LIGHT; do
    OUTPUT="assets/fonts/noto_sans_light_${SIZE}.c"
    echo "  Generating noto_sans_light_${SIZE} -> $OUTPUT"

    lv_font_conv \
        --font "$FONT_LIGHT" --size "$SIZE" --range "$UNICODE_RANGES" \
        --font "$FONT_CJK_SC" --size "$SIZE" --range "$WIZARD_CJK,$CJK_FALLBACK_SYMBOLS" \
        --font "$FONT_CJK_JP" --size "$SIZE" --range "$WIZARD_CJK" \
        --bpp 4 --format lvgl \
        --no-compress \
        -o "$OUTPUT"
    # Strip const so CjkFontManager can set fallback pointers at runtime
    if [[ "$OSTYPE" == "darwin"* ]]; then
        sed -i '' 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
    else
        sed -i 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
    fi
done

# Generate Bold weight
echo ""
echo "Bold weight:"
for SIZE in $SIZES_BOLD; do
    OUTPUT="assets/fonts/noto_sans_bold_${SIZE}.c"
    echo "  Generating noto_sans_bold_${SIZE} -> $OUTPUT"

    lv_font_conv \
        --font "$FONT_BOLD" --size "$SIZE" --range "$UNICODE_RANGES" \
        --font "$FONT_CJK_SC" --size "$SIZE" --range "$WIZARD_CJK,$CJK_FALLBACK_SYMBOLS" \
        --font "$FONT_CJK_JP" --size "$SIZE" --range "$WIZARD_CJK" \
        --bpp 4 --format lvgl \
        --no-compress \
        -o "$OUTPUT"
    # Strip const so CjkFontManager can set fallback pointers at runtime
    if [[ "$OSTYPE" == "darwin"* ]]; then
        sed -i '' 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
    else
        sed -i 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
    fi
done

# Generate Source Code Pro Monospace (for console/terminal)
FONT_MONO=assets/fonts/SourceCodePro-Regular.ttf
SIZES_MONO="8 10 12 14 16 18 20 24"

if [ -f "$FONT_MONO" ]; then
    echo ""
    echo "Source Code Pro (Monospace):"
    for SIZE in $SIZES_MONO; do
        OUTPUT="assets/fonts/source_code_pro_${SIZE}.c"
        echo "  Generating source_code_pro_${SIZE} -> $OUTPUT"

        lv_font_conv \
            --font "$FONT_MONO" --size "$SIZE" --bpp 4 --format lvgl \
            --range "$UNICODE_RANGES" \
            \
            -o "$OUTPUT"
        # De-const only source_code_pro_14: it is a MOVED face (ESP32 loads its
        # glyph data from a runtime .bin and struct-copies into the symbol at
        # boot; Plan A fonts->frogfs move), so ui_fonts.h declares it non-const.
        # The .c definition must match or gcc errors with "conflicting type
        # qualifiers". The other mono sizes are NOT moved and stay const.
        if [ "$SIZE" = "14" ]; then
            if [[ "$OSTYPE" == "darwin"* ]]; then
                sed -i '' 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
            else
                sed -i 's/^const lv_font_t /lv_font_t /' "$OUTPUT"
            fi
        fi
    done
else
    echo ""
    echo "Source Code Pro not found ($FONT_MONO) - skipping monospace fonts"
    echo "Download from: https://github.com/adobe-fonts/source-code-pro/tree/release/TTF"
fi

# Generate CJK runtime .bin files (full character set, loaded at runtime)
if [ -n "$RUNTIME_CJKCHARS" ]; then
    echo ""
    echo "CJK runtime .bin files (full character set):"
    mkdir -p assets/fonts/cjk

    echo "  Regular weight:"
    for SIZE in $SIZES_REGULAR; do
        OUTPUT="assets/fonts/cjk/noto_sans_cjk_${SIZE}.bin"
        echo "    Generating noto_sans_cjk_${SIZE}.bin"
        lv_font_conv \
            --font "$FONT_CJK_SC" --size "$SIZE" --range "$RUNTIME_CJKCHARS" \
            --font "$FONT_CJK_JP" --size "$SIZE" --range "$RUNTIME_CJKCHARS" \
            --bpp 4 --format bin \
            \
            -o "$OUTPUT"
    done

    echo "  Bold weight:"
    for SIZE in $SIZES_BOLD; do
        OUTPUT="assets/fonts/cjk/noto_sans_cjk_bold_${SIZE}.bin"
        echo "    Generating noto_sans_cjk_bold_${SIZE}.bin"
        lv_font_conv \
            --font "$FONT_CJK_SC" --size "$SIZE" --range "$RUNTIME_CJKCHARS" \
            --font "$FONT_CJK_JP" --size "$SIZE" --range "$RUNTIME_CJKCHARS" \
            --bpp 4 --format bin \
            \
            -o "$OUTPUT"
    done

    echo "  Light weight:"
    for SIZE in $SIZES_LIGHT; do
        OUTPUT="assets/fonts/cjk/noto_sans_cjk_light_${SIZE}.bin"
        echo "    Generating noto_sans_cjk_light_${SIZE}.bin"
        lv_font_conv \
            --font "$FONT_CJK_SC" --size "$SIZE" --range "$RUNTIME_CJKCHARS" \
            --font "$FONT_CJK_JP" --size "$SIZE" --range "$RUNTIME_CJKCHARS" \
            --bpp 4 --format bin \
            \
            -o "$OUTPUT"
    done

    BIN_COUNT=$(ls -1 assets/fonts/cjk/*.bin 2>/dev/null | wc -l)
    echo "  Generated $BIN_COUNT .bin files"

    # Record the exact codepoint set baked into the runtime .bin files. This is
    # the source of truth for check_cjk_font_staleness.sh — it must compare a
    # translation's needed glyphs against what's actually in the .bin runtime
    # set, NOT against the .c fonts (which only carry the 12-codepoint wizard
    # subset and would otherwise report the whole CJK set as perpetually
    # "missing"). One "0xXXXX" per line, sorted, matching the format emitted by
    # the staleness check's char extractor.
    MANIFEST="assets/fonts/cjk/.cjk_codepoints.manifest"
    echo "$RUNTIME_CJKCHARS" | tr ',' '\n' | sort > "$MANIFEST"
    echo "  Wrote codepoint manifest ($RUNTIME_CJK_COUNT entries) -> $MANIFEST"

    # Print filenames are user text, so they get the common-hanzi + kana set
    # (translations/cjk_filename_fonts.py), minus what the bins above carry,
    # at the sizes the filename labels use. CjkFontManager chains a filename
    # bin behind a translation bin of the same pixel size.
    FILENAME_CJKCHARS="$(python3 scripts/translations/cjk_filename_fonts.py --codepoints)" || {
        echo "ERROR: cjk_filename_fonts.py failed - refusing to bake filename fonts" >&2
        exit 1
    }
    FILENAME_SIZES="$(python3 scripts/translations/cjk_filename_fonts.py --sizes)" || exit 1
    FILENAME_RANGE="$(printf '%s' "$FILENAME_CJKCHARS" | paste -sd, -)"
    echo ""
    echo "CJK filename .bin files ($(printf '%s\n' "$FILENAME_CJKCHARS" | wc -l | tr -d ' ') codepoints):"
    mkdir -p assets/fonts/cjk/filename
    rm -f assets/fonts/cjk/filename/*.bin
    for SIZE in $FILENAME_SIZES; do
        OUTPUT="assets/fonts/cjk/filename/noto_sans_cjk_filename_${SIZE}.bin"
        echo "    Generating noto_sans_cjk_filename_${SIZE}.bin"
        lv_font_conv \
            --font "$FONT_CJK_SC" --size "$SIZE" --range "$FILENAME_RANGE" \
            --font "$FONT_CJK_JP" --size "$SIZE" --range "$FILENAME_RANGE" \
            --bpp 4 --format bin \
            -o "$OUTPUT"
    done
    printf '%s\n' "$FILENAME_CJKCHARS" > assets/fonts/cjk/filename/.filename_codepoints.manifest

    echo ""
    echo "Hangul .bin files:"
    ./scripts/regen_hangul_fonts.sh
else
    echo ""
    echo "WARNING: No CJK characters extracted - skipping .bin generation"
fi

echo ""
echo "Done! Generated text fonts with extended Unicode support."
echo ""
echo "Supported character sets:"
echo "  - ASCII (0x20-0x7F)"
echo "  - Western European: é, è, ê, ñ, ü, ö, ß, etc."
echo "  - Central European: ą, ę, ł, ő, etc."
echo "  - Cyrillic: А-Яа-я (Russian, Ukrainian, etc.)"
echo "  - CJK wizard (compiled .c): 20 codepoints for welcome page"
echo "  - CJK runtime (.bin): Translation glyphs for Chinese, Japanese, Korean and other locales"
echo ""
echo "Rebuild the project: make -j"
