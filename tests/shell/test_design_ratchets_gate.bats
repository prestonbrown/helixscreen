#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/design_ratchets.py and its qc wrapper, scripts/qc/design_ratchets.sh.
#
# The architecture ratchets warn instead of failing (prestonbrown/helixscreen#2004), and the
# warning is only worth having if it names the rule, why it exists, where it is written down
# and the exact new site, and never fires on a site the change did not add. Each rule is
# driven here through a scratch repository that carries this tree's scripts, so the checker
# each rule calls is the real one.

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
    BASE_SHA=$(git -C "$REPO" rev-parse --short=9 HEAD)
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

# --- the qc wrapper and the driver -----------------------------------------------

qc_design() { # <staged-only>
    run bash -c '
        STAGED_ONLY="$2"; QC_TMP="$(mktemp -d)"; export QC_TMP
        . scripts/qc/_lib.sh; . scripts/qc/design_ratchets.sh
        cd "$1" && qc_design_ratchets; rc=$?
        echo "--- note:"; cat "$QC_TMP/design_ratchets.note" 2>/dev/null; exit $rc' _ "$REPO" "$1"
}

# AmsBackend's virtual count ratchets down: the header at its ceiling takes no net new hook.
ams_header_at_ceiling() { # <extra-count>: the committed header holds ceiling+N virtuals
    local ceiling n
    ceiling=$(python3 -c 'import sys; sys.path.insert(0, "scripts"); import design_ratchets as d; print(d.AMS_BACKEND_VIRTUAL_CEILING)')
    {
        printf 'class AmsBackend {\npublic:\n    virtual ~AmsBackend() = default;\n'
        for ((n = 1; n <= ceiling + ${1:-0}; n++)); do
            printf '    [[nodiscard]] virtual int hook_%d() const { return 0; }\n' "$n"
        done
        printf '};\n'
    } >"$REPO/include/ams_backend.h"
    git -C "$REPO" add include/ams_backend.h
    git -C "$REPO" commit -qm "the AMS base at its ceiling"
}

