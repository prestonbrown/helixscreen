#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-test for scripts/design_ratchets.py (#2004): the warning names the rule,
# why it exists, its doc and the new site. Driven in a scratch repo carrying
# this tree's scripts.

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    unset GIT_DIR GIT_INDEX_FILE GIT_WORK_TREE GIT_PREFIX
    SRC="$PWD"
    REPO="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$REPO/scripts/qc" "$REPO/src/ui" "$REPO/src/printer" "$REPO/include" "$REPO/ui_xml"
    cp scripts/*.py "$REPO/scripts/"
    cp scripts/qc/_lib.sh scripts/qc/design_ratchets.sh "$REPO/scripts/qc/"
    # lvgl96_rename.py reads the deprecated names from LVGL's own headers.
    mkdir -p "$REPO/lib" && ln -s "$SRC/lib/lvgl" "$REPO/lib/lvgl"
    git -C "$REPO" init -q -b main
    git -C "$REPO" config user.email t@example.com
    git -C "$REPO" config user.name t
    printf 'namespace helix {\nvoid nav();\n}\n' > "$REPO/include/ui_nav.h"
    printf 'namespace helix {\nvoid nav() {}\n}\n' > "$REPO/src/ui/ui_nav.cpp"
    printf 'namespace helix {\nint ready = 1;\n}\n' > "$REPO/src/printer/state.cpp"
    printf 'class OldGlobal { int x; };\n' > "$REPO/src/printer/old.cpp"
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm base
    git -C "$REPO" checkout -qb feature
}

ratchets() { # <mode...>
    run bash -c 'cd "$1" && shift && python3 scripts/design_ratchets.py "$@"' _ "$REPO" "$@"
}

stage() { # <path> <text>
    printf '%s\n' "$2" >> "$REPO/$1"
    git -C "$REPO" add "$1"
}

@test "a staged global declaration warns with the rule, why, its doc and the new file:line" {
    stage src/printer/state.cpp 'class NewGlobal { int y; };'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "Design ratchet: namespace grew by 1" "$output"
    contains "Why the rule exists:" "$output"
    contains "docs/devel/DEVELOPMENT.md" "$output"
    contains "src/printer/state.cpp:4:" "$output"
    contains "Ratchet: <rule>: <reason>" "$output"
}
