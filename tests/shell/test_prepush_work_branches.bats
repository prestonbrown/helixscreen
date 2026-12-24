#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# pre-push runs no quality sweep for a work-branch push (patch drift only), and a
# push that reaches main, release/* or a tag with everything. The hook runs against

load helpers

HOOK="$BATS_TEST_DIRNAME/../../.githooks/pre-push"

setup() {
    export HELIX_LAND_GATE_STAMP_DIR="$BATS_TEST_TMPDIR/stamps"
    export HELIX_LAND_GATE_SHARED_STAMP_DIR="$BATS_TEST_TMPDIR/shared-stamps"
    unset HELIX_PREPUSH_FULL HELIX_PREPUSH_IN_PLACE
    ROOT="$BATS_TEST_TMPDIR/repo"
    git init -q -b main "$ROOT"
    git -C "$ROOT" config user.email t@t
    git -C "$ROOT" config user.name t
    mkdir -p "$ROOT/scripts" "$ROOT/lib"
    printf '#!/bin/sh\necho "ran: quality-checks logs=$HELIX_QC_LOG_DIR args=[$*]"\n' \
        >"$ROOT/scripts/quality-checks.sh"
    chmod +x "$ROOT/scripts/quality-checks.sh"
    local gate
    for gate in check_clang_diagnostics check_patch_drift; do
        printf 'print("ran: %s")\n' "$gate" >"$ROOT/scripts/$gate.py"
    done
    touch "$ROOT/lib/.keep"
    echo base >"$ROOT/f"
    git -C "$ROOT" add -A
    git -C "$ROOT" commit -qm base
    BASE=$(git -C "$ROOT" rev-parse HEAD)
    echo tip >"$ROOT/f"
    git -C "$ROOT" commit -qam tip
    TIP=$(git -C "$ROOT" rev-parse HEAD)
}

push() { # <remote ref>[=<sha>]...: one stdin line per ref, each pushing TIP (or <sha>) over BASE
    local lines="" ref sha
    for ref in "$@"; do
        sha=$TIP
        case "$ref" in *=*) sha=${ref#*=} ref=${ref%%=*} ;; esac
        lines="${lines}refs/heads/x $sha $ref $BASE"$'\n'
    done
    run env -u GIT_DIR -u GIT_WORK_TREE -u GIT_INDEX_FILE -u GIT_OBJECT_DIRECTORY \
        bash -c 'cd "$1" && printf "%s" "$2" | bash "$3"' _ "$ROOT" "$lines" "$HOOK"
}

@test "a push that reaches main, release/* or a tag runs every gate, the clang one included" {
    echo dirty >"$ROOT/f" # the isolated path is where the clang gate runs separately
    local refs
    for refs in refs/heads/main refs/heads/release/1.1 refs/tags/v1.2.0 "refs/heads/main refs/heads/fix/thing"; do
        push $refs
        # args=[]: no --staged-only, so the whole-tree gates a commit never ran run too.
        [ "$status" -eq 0 ] && [[ "$output" == *"logs=$(cd "$ROOT" && pwd -P)/build/qc-logs args=[]"* ]] &&
            [[ "$output" == *"ran: check_clang_diagnostics"* && "$output" != *skip_push_only* ]] ||
            { echo "row $refs: $output"; return 1; }
    done
}

@test "a work-branch push runs no quality sweep, and still asks patch drift" {
    echo dirty >"$ROOT/f"
    push refs/heads/fix/thing
    [ "$status" -eq 0 ] || fail "$output"
    lacks "ran: quality-checks" "$output"
    contains "a work-branch push runs no quality sweep" "$output"
    lacks "ran: check_clang_diagnostics" "$output"
    contains "ran: check_patch_drift" "$output"
    printf 'import sys\nprint("ran: check_patch_drift")\nsys.exit(1)\n' >"$ROOT/scripts/check_patch_drift.py"
    push refs/heads/fix/thing
    [ "$status" -eq 1 ]
    contains "Patch drift is in YOUR WORKING TREE" "$output"
    lacks "ran: quality-checks" "$output"
}
@test "a push that would sweep another ref's commit instead of main's is refused" {
    push refs/heads/main=$BASE refs/heads/fix/thing
    [ "$status" -eq 1 ]
    contains "would leave" "$output"
    lacks "ran: quality-checks" "$output"
    push refs/heads/fix/thing=$BASE refs/heads/main
    [ "$status" -eq 0 ]
}
