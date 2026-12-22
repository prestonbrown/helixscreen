#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for detect_klipper_user() in platform.sh
# Tests the detection cascade: systemd → process → printer_data → well-known → fallback

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Reset globals before each test
    KLIPPER_USER=""
    KLIPPER_HOME=""
    INIT_SCRIPT_DEST=""
    PREVIOUS_UI_SCRIPT=""
    AD5M_FIRMWARE=""
    K1_FIRMWARE=""
    INSTALL_DIR="/opt/helixscreen"
    TMP_DIR="/tmp/helixscreen-install"
    # The printer_data scan reads this instead of the host's /home, whose
    # contents vary by machine and by whatever else is running on it.
    export KLIPPER_HOMES_ROOT="$BATS_TEST_TMPDIR/home"
    mkdir -p "$KLIPPER_HOMES_ROOT"

    # Source common.sh + platform.sh (skip source guards by unsetting them).
    # platform.sh calls common.sh's validate_install_dir/validate_tmp_dir; the
    # bundled installer always carries both.
    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # common.sh defines the real log_* (they print to stderr, which bats folds
    # into $output). Restore helpers.bash's silent stubs.
    load helpers
}


@test "systemd detection takes the service user and its home" {
    mock_command_script "systemctl" '
        case "$1" in
            show) echo "biqu" ;;
            *) exit 1 ;;
        esac'
    mock_command "id" ""

    detect_klipper_user
    [ "$KLIPPER_USER" = "biqu" ]
    [ -n "$KLIPPER_HOME" ]
}

@test "a host with no usable Klipper user ends at root and /root" {
    local name systemd ps
    while IFS='|' read -r name systemd ps; do
        if [ "$systemd" = - ]; then
            mock_command_fail "systemctl"
        else
            mock_command_script "systemctl" "[ \"\$1\" = show ] && echo '$systemd' || exit 1"
        fi
        mock_command "ps" "$ps"
        mock_command_fail "id"
        KLIPPER_USER="" KLIPPER_HOME=""
        detect_klipper_user
        [ "$KLIPPER_USER|$KLIPPER_HOME" = "root|/root" ] ||
            { echo "row: $name: got '$KLIPPER_USER|$KLIPPER_HOME'"; return 1; }
    done <<'ROWS'
no systemd, idle process table|-|
empty service user||
root service user|root|
no klipper process|-|root     bash
ROWS
}


@test "without systemd: process, then printer_data owner, then well-known user" {
    mock_command_fail "systemctl"
    local name ps ids pd want
    while IFS='|' read -r name ps ids pd want; do
        rm -rf "$KLIPPER_HOMES_ROOT"; mkdir -p "$KLIPPER_HOMES_ROOT"
        [ -z "$pd" ] || mkdir -p "$KLIPPER_HOMES_ROOT/$pd/printer_data"
        mock_command "ps" "$ps"
        mock_command_script "id" "case ' $ids ' in *\" \$1 \"*) exit 0;; *) exit 1;; esac"
        KLIPPER_USER="" KLIPPER_HOME=""
        detect_klipper_user
        [ "$KLIPPER_USER" = "$want" ] || { echo "row: $name: got '$KLIPPER_USER', want '$want'"; return 1; }
    done <<'ROWS'
running process|biqu     klipper|biqu||biqu
printer_data owner||testuser|testuser|testuser
printer_data of a missing user||root|testuser|root
biqu before pi||biqu pi mks qidi||biqu
ROWS
    rm -rf "$KLIPPER_HOMES_ROOT"; mkdir -p "$KLIPPER_HOMES_ROOT/testuser/printer_data"
    mock_command "id" ""
    detect_klipper_user
    [ "$KLIPPER_HOME" = "$KLIPPER_HOMES_ROOT/testuser" ]
}






# These tests exercise the actual detection logic with mocked environments.
# Since detect_platform() reads real filesystem paths, we redefine it inline
# with controlled inputs (same pattern as the bitness tests).
