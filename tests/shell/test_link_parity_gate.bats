#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_link_parity.py - the variant-link parity gate.
#
# The fbdev binary is linked from a prerequisite list written out by hand
# beside the main link's, and a gap between them surfaces only as
# undefined references in the one configuration that compiles the missing
# object in. These tests seed that drift into a copy of the build files and
# require the gate to name the object, so a gate that stopped comparing
# anything could not pass them.

GATE="scripts/check_link_parity.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    REPO="$PWD"
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/link_parity"
    mkdir -p "$WORK"
}

# A tree make can parse whose files are the repository's own, except for the
# .mk file a test copies in and edits. Drift is never seeded into the working
# tree: other sessions build and commit from this checkout. build/ is a fresh
# directory so the parse-time stamps land in the fixture.
make_tree() {
    TREE="$WORK/tree"
    rm -rf "$TREE"
    mkdir -p "$TREE/mk" "$TREE/build"
    local entry name
    for entry in "$REPO"/* "$REPO"/.[!.]*; do
        name="$(basename "$entry")"
        case "$name" in mk|build) continue ;; esac
        ln -s "$entry" "$TREE/$name"
    done
    for entry in "$REPO"/mk/*; do
        ln -s "$entry" "$TREE/mk/$(basename "$entry")"
    done
}

# Replace a symlinked mk/ file with a copy edited by sed expression $2.
edit_mk() {
    local file="$1" expr="$2"
    rm "$TREE/mk/$file"
    sed "$expr" "$REPO/mk/$file" > "$TREE/mk/$file"
    if cmp -s "$REPO/mk/$file" "$TREE/mk/$file"; then
        fail "sed '$expr' left mk/$file unchanged; the seed no longer matches the file"
    fi
}

# --- the real tree passes ----------------------------------------------------

@test "passes on the repository as committed" {
    run python3 "$GATE" --repo-root "$(scratch_tree)"
    [ "$status" -eq 0 ] || fail "gate failed on the real tree: $output"
    contains "variant links match" "$output"
    # Every variant platform in mk/cross.mk was actually compared.
    contains "pi-both/fbdev" "$output"
    contains "pi32-both/fbdev" "$output"
    contains "x86-both/fbdev" "$output"
}

# --- seeded drift ------------------------------------------------------------

@test "fails when the fbdev link drops an object the main link uses" {
    make_tree
    edit_mk pi-dual-link.mk 's/ \$(REMOTE_LINENOISE_OBJ) \\$/ \\/'
    run python3 "$GATE" --repo-root "$TREE" --platform pi-both
    [ "$status" -eq 1 ] || fail "expected exit 1, got $status: $output"
    contains "build/pi-fbdev/bin/helix-screen does not link build/pi/obj/linenoise.o" "$output"
}

# --- wiring --------------------------------------------------------------------

