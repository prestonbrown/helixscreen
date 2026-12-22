#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `install.sh --uninstall` must still print its result line. uninstall() arms
# its own EXIT trap for the sentinel sweep; that trap has to carry the exit
# report and the scratch-dir cleanup main.sh armed, with the run's exit status.

setup() {
    load helpers
    # The bundle minus its trailing `main "$@"`: sourcing it defines every
    # function and arms main.sh's real traps without running an install.
    BUNDLE_NO_MAIN="$BATS_TEST_TMPDIR/install-no-main.sh"
    sed '/^# Run main$/,$d' "$INSTALL_BUNDLE" > "$BUNDLE_NO_MAIN"
}

# Run uninstall() in a fresh shell; the first step after the trap is armed
# ends the run with the given status.
_uninstall_trap_path() { # shell status
    "$1" -c '
        . "$1"
        PROGRESS=1
        PROGRESS_RESULT_SENT=0
        INSTALL_DIR="$2/opt/helixscreen"
        HELIX_STATE_VAR_LIB="$2/var"
        SUDO=""
        _want=$3
        _drop_uninstalling_sentinel() { exit "$_want"; }
        uninstall
    ' _ "$BUNDLE_NO_MAIN" "$BATS_TEST_TMPDIR" "$2" 2>&1
}

@test "uninstall prints an ok or fail result line and keeps its status" {
    local sh_bin code want
    for sh_bin in bash dash; do
        command -v "$sh_bin" >/dev/null 2>&1 || continue
        while IFS='|' read -r code want; do
            run _uninstall_trap_path "$sh_bin" "$code"
            [ "$status" -eq "$code" ] && [[ "$output" == *"result	$want"* ]] ||
                { echo "row: $sh_bin $code: $status $output"; return 1; }
        done <<'ROWS'
0|ok
7|fail	exit 7
ROWS
    done
}

@test "a TERM during uninstall ends the run instead of resuming" {
    command -v dash >/dev/null 2>&1 || skip "dash not installed"
    run dash -c '
        . "$1"
        PROGRESS=1
        PROGRESS_RESULT_SENT=0
        INSTALL_DIR="$2/opt/helixscreen"
        HELIX_STATE_VAR_LIB="$2/var"
        SUDO=""
        _drop_uninstalling_sentinel() { kill -TERM $$; echo AFTER; }
        uninstall
        echo AFTER_UNINSTALL
    ' _ "$BUNDLE_NO_MAIN" "$BATS_TEST_TMPDIR"
    [ "$status" -eq 143 ] || fail "exited $status, wanted 143"
    lacks AFTER "$output" || fail "script resumed after TERM"
    contains "result	fail	interrupted" "$output" || fail "no interrupted line: $output"
}
