#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Regression tests for the uninstall-reinstall race hardening:
#   - moonraker [update_manager helixscreen] section must be removed BEFORE
#     INSTALL_DIR (so an auto-refresh or mid-uninstall Mainsail click can't
#     race a re-extract against us)
#   - .uninstalling sentinel must be dropped at the start and swept at the end
#   - helixscreen-update.service template must check for the sentinel
#   - uninstall.sh must refuse to run from inside INSTALL_DIR (self-delete)
#   - install.sh --uninstall must refuse the same when $0 is inside INSTALL_DIR

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Source the bundled uninstall.sh (the case guard skips main)
    . "$UNINSTALL_BUNDLE"

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export HELIX_INSTALL_DIRS="$INSTALL_DIR"
    export HELIX_INIT_SCRIPTS=""
    export HELIX_PROCESSES=""
    export INIT_SYSTEM="sysv"
    export AD5M_FIRMWARE=""
    export SUDO=""
    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var/lib/helixscreen"
    export HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root/.helixscreen"
}

# Sentinel helpers

# helixscreen-update.service hard-codes these two paths, so they must match.
@test "uninstalling sentinel paths are the ones the shipped update unit tests" {
    grep -q "/var/lib/helixscreen/.uninstalling" "$WORKTREE_ROOT/config/helixscreen-update.service"
    grep -q "@@INSTALL_PARENT@@/.helixscreen/.uninstalling" "$WORKTREE_ROOT/config/helixscreen-update.service"
    local dir var want got t="$BATS_TEST_TMPDIR"
    while IFS='|' read -r dir var want; do
        got=$(INSTALL_DIR="$dir" HELIX_STATE_VAR_LIB="$var" _uninstalling_sentinel_paths | sort | tr '\n' ' ')
        [ "$got" = "$want " ] || { echo "row: $dir/$var: got '$got', want '$want'"; return 1; }
    done <<ROWS
||/var/lib/helixscreen/.uninstalling
$t/opt/helixscreen|$t/var|$t/opt/.helixscreen/.uninstalling $t/var/.uninstalling
/helixscreen|$t/var|$t/var/.uninstalling
ROWS
}

@test "the uninstalling sentinel drops into both places, twice over, and sweeps away" {
    local parent="$BATS_TEST_TMPDIR/opt"
    _drop_uninstalling_sentinel
    _drop_uninstalling_sentinel
    [ -f "$parent/.helixscreen/.uninstalling" ]
    [ -f "$HELIX_STATE_VAR_LIB/.uninstalling" ]
    _sweep_uninstalling_sentinel
    [ ! -f "$parent/.helixscreen/.uninstalling" ]
    [ ! -f "$HELIX_STATE_VAR_LIB/.uninstalling" ]
}

# Order-of-operations: moonraker section gone BEFORE install dir

# Sentinel-aware update.service template

# Self-delete guards

@test "guard_self_delete refuses to run from inside INSTALL_DIR, trailing slash or not" {
    local dir="$BATS_TEST_TMPDIR/opt/helixscreen" slash
    mkdir -p "$dir"
    cp "$UNINSTALL_BUNDLE" "$dir/uninstall.sh"
    for slash in "" /; do
        echo "row: $slash"
        INSTALL_DIR="$dir$slash" run sh "$dir/uninstall.sh" --force
        [ "$status" -ne 0 ] || { echo "row: '$slash': ran"; return 1; }
        contains "Refusing to run" "$output"
        [ -f "$dir/uninstall.sh" ]
    done
}

@test "install.sh --uninstall refuses when \$0 is inside INSTALL_DIR" {
    INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR"
    cp "$INSTALL_BUNDLE" "$INSTALL_DIR/install.sh"

    run sh "$INSTALL_DIR/install.sh" --uninstall
    [ "$status" -ne 0 ]
    echo "$output" | grep -qi "Refusing to run --uninstall"
    [ -d "$INSTALL_DIR" ]
    [ -f "$INSTALL_DIR/install.sh" ]
}

# Sentinel sweep — file is actually removed, not just the parent dir

# Determinism: every consumer builds its own bundle, and they must agree byte for byte

@test "both bundlers regenerate identical output, pins included" {
    local pins="$BATS_TEST_TMPDIR/pins.txt" a="$BATS_TEST_TMPDIR/a.sh" b="$BATS_TEST_TMPDIR/b.sh"
    "$WORKTREE_ROOT/scripts/bundle-uninstaller.sh" -o "$a"
    diff "$UNINSTALL_BUNDLE" "$a"
    "$WORKTREE_ROOT/scripts/bundle-installer.sh" -o "$a"
    diff "$INSTALL_BUNDLE" "$a"
    printf 'pi %s\nmips %s\n' "$(printf 'a%.0s' $(seq 64))" "$(printf 'b%.0s' $(seq 64))" > "$pins"
    HELIX_VERIFY_PINS="$pins" "$WORKTREE_ROOT/scripts/bundle-installer.sh" -o "$a"
    HELIX_VERIFY_PINS="$pins" "$WORKTREE_ROOT/scripts/bundle-installer.sh" -o "$b"
    diff "$a" "$b"
    grep -q "mips) echo \"$(printf 'b%.0s' $(seq 64))\" ;;" "$a"
    # The generated table comes after signature.sh's empty one, so it is the one that runs.
    [ "$(grep -c '^_helix_verify_pin() {$' "$a")" -eq 2 ]
    [ "$(grep -n '^_helix_verify_pin() {$' "$a" | tail -1 | cut -d: -f1)" -gt \
        "$(grep -n '^# Module: signature.sh' "$a" | cut -d: -f1)" ]
}

@test "bundle-installer.sh refuses a malformed pins file rather than drop a platform" {
    local pins="$BATS_TEST_TMPDIR/pins.txt"
    printf 'pi deadbeef\n' > "$pins"
    run env HELIX_VERIFY_PINS="$pins" "$WORKTREE_ROOT/scripts/bundle-installer.sh" -o "$BATS_TEST_TMPDIR/x.sh"
    [ "$status" -ne 0 ]
    [[ "$output" == *"malformed pin line 1"* ]]
}
