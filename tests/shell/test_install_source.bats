#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# install.sh --source: the channel that installed this copy, kept as one
# allowlisted word in config/.install_source for the opt-in telemetry.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LIB="$WORKTREE_ROOT/scripts/lib/installer"

setup() {
    load helpers
    local bats_traps
    bats_traps="$(trap -p EXIT INT TERM HUP)"
    for m in common logo host_profile platform permissions requirements competing_uis desktop release service moonraker kiauh printer_seed plan uninstall main; do
        . "$LIB/$m.sh"
    done
    trap - ERR EXIT INT TERM HUP
    eval "$bats_traps"
    export SUDO=""
    INSTALL_DIR="$BATS_TEST_TMPDIR/install"
    mkdir -p "$INSTALL_DIR/config"
    MARKER="$INSTALL_DIR/config/.install_source"
    update_mode=false
    INSTALL_SOURCE_ARG=""
}

@test "every installer source is on the app's and the worker's allowlists" {
    run install_source_allowlist
    [ "$status" -eq 0 ]
    [ -n "$output" ]
    for s in $output; do
        grep -q "\"$s\"" "$WORKTREE_ROOT/src/update/install_provenance.cpp"
        grep -q "\"$s\"" "$WORKTREE_ROOT/server/telemetry-worker/src/schema.ts"
    done
}

@test "--source keeps a listed name, maps any other to other, and requires a value" {
    parse_installer_args --source kiauh
    [ "$INSTALL_SOURCE_ARG" = kiauh ]
    parse_installer_args --source '/home/alice/my script'
    [ "$INSTALL_SOURCE_ARG" = other ]
    parse_installer_args --source KIAUH
    [ "$INSTALL_SOURCE_ARG" = other ]
    run parse_installer_args --source
    [ "$status" -ne 0 ]
    [[ "$output" == *"--source requires"* ]]
}

# Columns: --update, marker before, --source, marker after ("-" is none).
@test "the marker: a fresh install names one, --update and a reinstall keep it unless told otherwise" {
    local update before arg want got
    while read -r update before arg want; do
        rm -f "$MARKER"
        [ "$before" = - ] || printf '%s\n' "$before" > "$MARKER"
        [ "$arg" != - ] || arg=""
        update_mode="$update" INSTALL_SOURCE_ARG="$arg"
        record_install_source
        got=-
        [ ! -e "$MARKER" ] || got=$(cat "$MARKER")
        [ "$got" = "$want" ] || fail "update=$update before=$before source=$arg: $got"
    done <<'EOF'
false - helper-script helper-script
false - - curl
true kiauh - kiauh
true kiauh curl kiauh
true - - -
true - kiauh kiauh
true not-a-source curl curl
false kiauh - kiauh
false kiauh helix-installer helix-installer
EOF
}

@test "an unwritable config dir warns and does not fail the install" {
    INSTALL_DIR="$BATS_TEST_TMPDIR/does-not-exist"
    INSTALL_SOURCE_ARG=kiauh
    run record_install_source
    [ "$status" -eq 0 ]
    [ ! -e "$INSTALL_DIR/config/.install_source" ]
}
