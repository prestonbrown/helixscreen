#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# install.sh --progress: the machine-readable HELIX-PROGRESS stream on stdout.
# This is the step layer; whole runs are in test_install_e2e.bats.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
TAB=$'\t'

setup() {
    load helpers
    unset HELIX_INSTALL_VERBOSE
    export HELIX_INSTALL_TTY=0
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
}

@test "steps stream start then one terminal status, numbered, with tabs and newlines flattened" {
    PROGRESS=1
    STEP_TOTAL=4
    out=$( {
        step "Working" "Worked"; step_done "detail"
        step "A"; step_fail "boom"
        step "B"; step_skip
        step "stale"; step "Two${TAB}words"; step_done "line one
line two"
    } 2>/dev/null )
    expected=$(printf 'HELIX-PROGRESS\tstep\t%s\n' \
        "1${TAB}4${TAB}start${TAB}Working${TAB}" "1${TAB}4${TAB}ok${TAB}Worked${TAB}detail" \
        "2${TAB}4${TAB}start${TAB}A${TAB}" "2${TAB}4${TAB}fail${TAB}A${TAB}boom" \
        "3${TAB}4${TAB}start${TAB}B${TAB}" "3${TAB}4${TAB}skip${TAB}B${TAB}")
    [ "$(printf '%s\n' "$out" | head -6)" = "$expected" ] || fail "$out"
    # Opening a step closes a stale open one.
    [ "$(printf '%s\n' "$out" | awk -F'\t' 'NR > 6 && $5 == "start"' | wc -l)" -eq 2 ]
    [ "$(printf '%s\n' "$out" | awk -F'\t' 'NR > 6 && $5 == "ok"' | wc -l)" -eq 2 ]
    [ "$(printf '%s\n' "$out" | tail -1 | cut -f6-)" = "Two words${TAB}line one line two" ]
}
