#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the shellcheck gate, scripts/qc/shellcheck.sh.
#
# The gate covers scripts/ as well as the platform hooks and config/ init
# scripts: the installer modules, the launcher and the release tooling all ship
# to devices.

QC="scripts/qc/shellcheck.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    command -v shellcheck >/dev/null 2>&1 || skip "shellcheck not installed"
}

# make land-gate hands the gate its change (HELIX_QC_GATE_CHANGED): each script is
# linted on its own, so the changed ones are the ones to lint.
run_scoped() {
    local tree="$BATS_TEST_TMPDIR/tree" repo="$PWD"
    mkdir -p "$tree/scripts" "$tree/config/platform"
    printf '%s\n' "$@" >"$BATS_TEST_TMPDIR/changed"
    run bash -c 'cd "$1" && . "$2/scripts/qc/_lib.sh" && . "$2/scripts/qc/shellcheck.sh" &&
        QC_TMP=$(mktemp -d) STAGED_ONLY=false HELIX_QC_GATE_CHANGED="$3" QC_COUNTS=/dev/null qc_shellcheck' \
        _ "$tree" "$repo" "$BATS_TEST_TMPDIR/changed"
}

@test "at the land gate only the changed scripts are linted, and a dirty one fails" {
    mkdir -p "$BATS_TEST_TMPDIR/tree/scripts"
    printf '#!/bin/sh\nrm -rf $DIR/*\n' >"$BATS_TEST_TMPDIR/tree/scripts/bad.sh"
    printf '#!/bin/sh\necho ok\n' >"$BATS_TEST_TMPDIR/tree/scripts/clean.sh"
    run_scoped scripts/clean.sh docs/x.md
    echo "$output"
    [ "$status" -eq 0 ]
    [[ "$output" == *"(1 file(s) linted)"* ]] || return 1
    run_scoped scripts/bad.sh scripts/deleted.sh
    [ "$status" -ne 0 ]
    [[ "$output" == *"scripts/bad.sh"* ]]
}

@test "at the land gate a change to the gate itself lints every script, not just the changed paths" {
    local tree="$BATS_TEST_TMPDIR/tree"
    mkdir -p "$tree/assets/config/platform" "$tree/config"
    printf '#!/bin/sh\nrm -rf $DIR/*\n' >"$tree/assets/config/platform/hooks-x.sh"
    printf '#!/bin/sh\necho ok\n' >"$tree/config/x.init"
    run_scoped scripts/qc/shellcheck.sh
    [ "$status" -ne 0 ] || { echo "a gate change linted nothing: $output"; false; }
    [[ "$output" == *"assets/config/platform/hooks-x.sh"* ]] || { echo "$output"; false; }
    run_scoped .shellcheckrc
    [ "$status" -ne 0 ] || { echo "a config change linted nothing: $output"; false; }
}

@test "the full sweep lints platform hooks, names with a space, and config/ init scripts" {
    local tree="$BATS_TEST_TMPDIR/full" repo="$PWD" bad
    local -a dirty=("assets/config/platform/hooks-x.sh" "assets/config/platform/hook x.sh" "config/x.init")
    mkdir -p "$tree/assets/config/platform" "$tree/config"
    for bad in "${dirty[@]}"; do
        printf '#!/bin/sh\nrm -rf $DIR/*\n' >"$tree/$bad"
    done
    run bash -c 'cd "$1" && . "$2/scripts/qc/_lib.sh" && . "$2/scripts/qc/shellcheck.sh" &&
        QC_TMP=$(mktemp -d) STAGED_ONLY=false QC_COUNTS=/dev/null qc_shellcheck' _ "$tree" "$repo"
    [ "$status" -ne 0 ] || { echo "nothing was linted: $output"; false; }
    for bad in "${dirty[@]}"; do
        [[ "$output" == *"Run: shellcheck $bad"* ]] || { echo "row: $bad not reported: $output"; return 1; }
    done
}

@test "the gate wakes on every path it lints and on its own script and config" {
    local re
    re="$(bash -c '. scripts/qc/shellcheck.sh; echo "$QC_TRIGGER_qc_shellcheck"')"
    [ -n "$re" ] || { echo "no trigger"; false; }
    for p in config/helixscreen.init assets/config/platform/hooks-ad5m-kmod.sh scripts/x.sh \
        config/restore-user-config.sh scripts/qc/shellcheck.sh .shellcheckrc; do
        [[ "$p" =~ $re ]] || { echo "$p does not wake the gate"; false; }
    done
    [[ ! "docs/devel/X.md" =~ $re ]] || { echo "a doc wakes the gate"; false; }
}
