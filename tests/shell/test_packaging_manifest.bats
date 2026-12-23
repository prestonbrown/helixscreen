#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Regression tests for scripts/gen-packaging-manifest.sh — the single source
# of truth for which source-tree directories ship in HelixScreen packages.

# Overridable so the fixture case can be proven to FIRE against a hand-broken
# copy of the script.
SCRIPT="${HELIX_TEST_MANIFEST_SH:-scripts/gen-packaging-manifest.sh}"

@test "manifest enumerates a known fixture tree exactly" {
    # Run the script against a tree whose correct answer is written out by hand.
    local root="$BATS_TEST_TMPDIR/fixture"
    mkdir -p "$root"/ui_xml/components \
             "$root"/ui_xml/translations \
             "$root"/ui_xml/.hidden/nested \
             "$root"/assets/images/printers/prerendered \
             "$root"/assets/fonts \
             "$root"/assets/.cache \
             "$root"/config/themes

    run "$SCRIPT" "$root"
    [ "$status" -eq 0 ]

    local expected
    expected="assets
assets/fonts
assets/images
assets/images/printers
assets/images/printers/prerendered
config
config/themes
ui_xml
ui_xml/components
ui_xml/translations"

    if [ "$output" != "$expected" ]; then
        echo "--- expected ---"; printf '%s\n' "$expected"
        echo "--- actual ---";   printf '%s\n' "$output"
        return 1
    fi
}

@test "the seed-dir lint names a required directory the manifest drops" {
    local root="$BATS_TEST_TMPDIR/seeds"
    . scripts/code_lint.sh
    mkdir -p "$root/scripts"
    cp "$SCRIPT" "$root/scripts/gen-packaging-manifest.sh"
    while IFS= read -r dir; do mkdir -p "$root/$dir"; done < <(packaging_seed_dirs)
    cd "$root" || return 1
    run lint_packaging_seed_dirs
    [ "$status" -eq 0 ] || { echo "$output"; return 1; }

    rmdir assets/zoneinfo
    run lint_packaging_seed_dirs
    [ "$status" -eq 1 ]
    [[ "$output" == *"assets/zoneinfo"* ]]
}
