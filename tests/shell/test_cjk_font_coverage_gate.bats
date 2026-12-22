#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_cjk_font_coverage.py — the CJK artifact gate.
#
# The staleness gate compares translations against the MANIFEST, which is what
# the bake intended. This gate parses the .bin files themselves — the cmap
# tables lv_binfont_loader.c walks at runtime — so a stale, truncated or
# half-written bake cannot hide behind a freshly written manifest. Both gates
# green together mean: every CJK codepoint any locale needs resolves to a
# glyph in every shipped runtime font.
#
# The green fixture is the repo's real noto_sans_cjk_14.bin plus the real
# manifest, not a hand-built .bin: a synthetic fixture could not prove the
# parser against the format lv_font_conv actually emits (four cmap subtable
# types whose numeric codes come from the writer, not from LVGL's enum order).

GATE="scripts/check_cjk_font_coverage.py"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE="${BATS_TEST_TMPDIR:-$(mktemp -d)}/cjk_cov"
    mkdir -p "$FIXTURE/assets/fonts/cjk"
    cp assets/fonts/cjk/noto_sans_cjk_14.bin "$FIXTURE/assets/fonts/cjk/"
    cp assets/fonts/cjk/.cjk_codepoints.manifest "$FIXTURE/assets/fonts/cjk/"
    cp -r assets/fonts/cjk/filename "$FIXTURE/assets/fonts/cjk/"
    mkdir -p "$FIXTURE/ui_xml" "$FIXTURE/include/core"
    cp ui_xml/globals.xml "$FIXTURE/ui_xml/"
    cp include/cjk_font_faces.inc include/helix_features.h "$FIXTURE/include/"
    cp include/core/cjk_ranges.inc "$FIXTURE/include/core/"
}

run_gate() {
    run python3 "$GATE" --root "$FIXTURE" "$@"
}

@test "red when the manifest names a codepoint the bin does not carry" {
    printf '0x9fa5\n' >> "$FIXTURE/assets/fonts/cjk/.cjk_codepoints.manifest"
    run_gate
    [ "$status" -eq 1 ] || fail "uncovered manifest entry must fail, got $status: $output"
    echo "$output" | grep -q "0x9fa5" || fail "did not name the uncovered codepoint: $output"
    echo "$output" | grep -q "noto_sans_cjk_14.bin" || fail "did not name the file: $output"
}

@test "red when a filename character is in neither the translation nor the filename bins" {
    # 中 is in the level-1 list and the translation set, so the filename bins
    # leave it out. Dropping it from the translation manifest makes it theirs.
    sed -i '/^0x4e2d$/d' "$FIXTURE/assets/fonts/cjk/.cjk_codepoints.manifest"
    run_gate
    [ "$status" -eq 1 ] || fail "uncovered filename character must fail, got $status: $output"
    echo "$output" | grep -q "noto_sans_cjk_filename_.*中" || fail "did not name it: $output"
}

