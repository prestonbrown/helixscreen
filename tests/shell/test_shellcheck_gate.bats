#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the shellcheck gate, scripts/qc/shellcheck.sh.
#
# The gate must cover scripts/ as well as config/platform/*.sh and
# config/helixscreen.init: the installer modules, the launcher and the release
# tooling all ship to devices. Without it the failure is silent: staging scripts/helix-launcher.sh printed "No shell
# scripts staged for commit" and the commit sailed through.
#
# scripts/ carries pre-existing findings, so it is a ratchet rather than a hard
# gate: the files in SHELLCHECK_BASELINE report but do not block. The tests that
# matter most here are the two that keep that ratchet honest — a baselined file
# that has since been cleaned must leave the list, and a file outside the list
# must be clean. Without those the baseline silently becomes a permanent
# exemption list and the gate stops meaning anything.

QC="scripts/qc/shellcheck.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    command -v shellcheck >/dev/null 2>&1 || skip "shellcheck not installed"
}

# Read the gate's own config so these tests cannot drift from it.
gate_excludes() {
    grep '^SHELLCHECK_SCRIPTS_EXCLUDE=' "$QC" | cut -d'"' -f2
}

gate_baseline() {
    local first
    first=$(grep '^SHELLCHECK_BASELINE="' "$QC" | head -1)
    case "$first" in
        *\")  # opens and closes on one line (the empty baseline)
            # The sed range below cannot read this form: GNU sed starts
            # matching the end regex on the line AFTER the start match, so a
            # one-line value overruns into the next quote-terminated
            # assignment (SHELLCHECK_CONFIG_SCRIPTS="").
            first=${first#SHELLCHECK_BASELINE=\"}
            printf '%s\n' "${first%\"}"
            ;;
        *)    # multi-line list: opening assignment line, entries, closing quote
            sed -n '/^SHELLCHECK_BASELINE="/,/"$/p' "$QC" \
                | sed 's/^SHELLCHECK_BASELINE="//; s/"$//'
            ;;
    esac
}

# The path filter the staged-file branch uses. Extracted rather than restated,
# and it aborts on an empty result: an empty regex makes `grep -E` match
# everything, which would turn every scope test below into a false pass.
gate_filter() {
    local f
    f=$(grep '^SHELLCHECK_PATH_RE=' "$QC" | head -1 \
        | sed "s/^SHELLCHECK_PATH_RE='//; s/'$//")
    [ -n "$f" ] || { echo "could not extract the gate's path filter from $QC" >&2; return 1; }
    printf '%s\n' "$f"
}

# Does the gate's staged-file filter select $1?
filter_selects() {
    local filter
    filter=$(gate_filter) || return 2
    printf '%s\n' "$1" | grep -qE "$filter"
}

# Whether the gate's own filter, the shell's regular expression, selects $1.
gate_filter_selects() {
    local filter
    filter=$(gate_filter) || return 2
    bash -c '[[ "$1" =~ $2 ]]' _ "$1" "$filter"
}

# The exact invocation the gate uses for scripts/.
check_as_gate_does() {
    shellcheck -S warning -e "$(gate_excludes)" "$1" 2>/dev/null
}

# Every scripts/*.sh the gate would actually collect in full-scan mode.
gate_scripts() {
    git ls-files 'scripts/*.sh' 'scripts/**/*.sh' 2>/dev/null | sort -u
}

# scope (the actual bug)

# ratchet honesty

# severity behaviour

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

@test "the full sweep lints the platform hooks under assets/config/platform" {
    local tree="$BATS_TEST_TMPDIR/full" repo="$PWD"
    mkdir -p "$tree/assets/config/platform"
    printf '#!/bin/sh\nrm -rf $DIR/*\n' >"$tree/assets/config/platform/hooks-x.sh"
    run bash -c 'cd "$1" && . "$2/scripts/qc/_lib.sh" && . "$2/scripts/qc/shellcheck.sh" &&
        QC_TMP=$(mktemp -d) STAGED_ONLY=false QC_COUNTS=/dev/null qc_shellcheck' _ "$tree" "$repo"
    [ "$status" -ne 0 ] || { echo "the hooks were not linted: $output"; false; }
    [[ "$output" == *"assets/config/platform/hooks-x.sh"* ]] || { echo "$output"; false; }
}

@test "the full sweep lints a script whose name holds a space" {
    local tree="$BATS_TEST_TMPDIR/full" repo="$PWD"
    mkdir -p "$tree/assets/config/platform"
    printf '#!/bin/sh\nrm -rf $DIR/*\n' >"$tree/assets/config/platform/hook x.sh"
    run bash -c 'cd "$1" && . "$2/scripts/qc/_lib.sh" && . "$2/scripts/qc/shellcheck.sh" &&
        QC_TMP=$(mktemp -d) STAGED_ONLY=false QC_COUNTS=/dev/null qc_shellcheck' _ "$tree" "$repo"
    [ "$status" -ne 0 ] || { echo "the script was not linted: $output"; false; }
    [[ "$output" == *"shellcheck found issues in 1 file(s)"* ]] || { echo "$output"; false; }
    [[ "$output" == *"Run: shellcheck assets/config/platform/hook x.sh"* ]] || { echo "$output"; false; }
}

@test "the full sweep lints an init script at the top of config/" {
    local tree="$BATS_TEST_TMPDIR/full" repo="$PWD"
    mkdir -p "$tree/config"
    printf '#!/bin/sh\nrm -rf $DIR/*\n' >"$tree/config/x.init"
    run bash -c 'cd "$1" && . "$2/scripts/qc/_lib.sh" && . "$2/scripts/qc/shellcheck.sh" &&
        QC_TMP=$(mktemp -d) STAGED_ONLY=false QC_COUNTS=/dev/null qc_shellcheck' _ "$tree" "$repo"
    [ "$status" -ne 0 ] || { echo "the init script was not linted: $output"; false; }
    [[ "$output" == *"config/x.init"* ]] || { echo "$output"; false; }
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
