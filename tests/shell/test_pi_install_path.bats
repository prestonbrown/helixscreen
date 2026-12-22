#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for detect_pi_install_dir() and Pi install path logic in platform.sh
# Tests the ecosystem detection cascade:
#   1. klipper/moonraker dir in KLIPPER_HOME → ~/helixscreen
#   2. printer_data dir in KLIPPER_HOME → ~/helixscreen
#   3. moonraker.service active → ~/helixscreen
#   4. Fallback → /opt/helixscreen
# Also tests: INSTALL_DIR override and existing installs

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
    _USER_INSTALL_DIR=""
    # Empty by default so the existing-install probe cannot see a real install on
    # the machine running the suite. Tests that exercise it set their own list.
    _HELIX_KNOWN_INSTALL_DIRS=""

    # Source common.sh + platform.sh (skip source guards by unsetting them).
    # common.sh owns validate_install_dir/validate_tmp_dir, which platform.sh
    # calls; the bundled installer always carries both, so loading platform.sh
    # alone would test a shape that never ships.
    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # common.sh defines the real log_* (they print to stderr, which bats folds
    # into $output). Restore helpers.bash's silent stubs.
    load helpers
}

@test "any sign of a Klipper setup installs into the Klipper home" {
    local sign n=0
    for sign in klipper moonraker printer_data moonraker.service; do
        KLIPPER_HOME="$BATS_TEST_TMPDIR/home/u$((n += 1))"
        mkdir -p "$KLIPPER_HOME"
        if [ "$sign" = moonraker.service ]; then
            mock_command_script "systemctl" '[ "$1" = is-active ] && case " $* " in *" moonraker"*) exit 0 ;; esac; exit 1'
        else
            mkdir -p "$KLIPPER_HOME/$sign"
            mock_command_fail "systemctl"
        fi
        INSTALL_DIR="/opt/helixscreen"
        detect_pi_install_dir
        [ "$INSTALL_DIR" = "$KLIPPER_HOME/helixscreen" ] || { echo "row: $sign: got '$INSTALL_DIR'"; return 1; }
    done
}

# An update renames the install root, so its parent must be writable by the
# service user: a home the user owns qualifies, /opt only for root.
@test "with no Klipper setup, only a non-root user's own home beats /opt" {
    mock_command_fail "systemctl"
    local name user home want
    while IFS='|' read -r name user home want; do
        KLIPPER_USER="$user" KLIPPER_HOME="${home:+$BATS_TEST_TMPDIR/$home}" INSTALL_DIR="/opt/helixscreen"
        [ -z "$KLIPPER_HOME" ] || mkdir -p "$KLIPPER_HOME"
        detect_pi_install_dir
        want=${want/HOME/$KLIPPER_HOME}
        [ "$INSTALL_DIR" = "$want" ] || { echo "row: $name: got '$INSTALL_DIR', want '$want'"; return 1; }
    done <<ROWS
no user known||home/none|/opt/helixscreen
own home|$(id -un)|home/mine|HOME/helixscreen
root|root|root|/opt/helixscreen
home of another user|somebodyelse|home/other|/opt/helixscreen
no home|||/opt/helixscreen
ROWS
}

#
# An update applies by renaming the install root ("mv <root> <root>.old; mv <new>
# <root>"), which mutates the PARENT's directory entries — so the parent is what
# needs to be writable by the service user. /opt is root-owned and the service
# runs unprivileged, which leaves only install.sh's in-place fallback: delete the
# root's contents, then move the new ones in. That works, but it deletes before it
# moves. A home-owned parent keeps the atomic path available.

@test "an existing install pins the location" {
    # Relocating an install the user already has orphans the old tree and the
    # config in it. Whatever the cascade would pick, an install already on disk
    # wins.
    KLIPPER_USER="$(id -un)"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    mkdir -p "$KLIPPER_HOME/klipper"

    local existing="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$existing/bin"
    touch "$existing/bin/helix-screen"
    chmod +x "$existing/bin/helix-screen"
    _HELIX_KNOWN_INSTALL_DIRS="$existing"

    detect_pi_install_dir
    [ "$INSTALL_DIR" = "$existing" ]
}

@test "an ecosystem install outranks a stale install elsewhere" {
    KLIPPER_USER="$(id -un)"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    mkdir -p "$KLIPPER_HOME/helixscreen/bin"
    touch "$KLIPPER_HOME/helixscreen/bin/helix-screen"
    chmod +x "$KLIPPER_HOME/helixscreen/bin/helix-screen"

    local stale="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$stale/bin"
    touch "$stale/bin/helix-screen"
    chmod +x "$stale/bin/helix-screen"
    _HELIX_KNOWN_INSTALL_DIRS="$stale"

    detect_pi_install_dir
    [ "$INSTALL_DIR" = "$KLIPPER_HOME/helixscreen" ]
}

@test "an empty leftover directory is not an existing install" {
    # Uninstall leaves the directory behind on some platforms. Only the binary
    # makes it an install.
    KLIPPER_USER="$(id -un)"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    mkdir -p "$KLIPPER_HOME"
    mock_command_fail "systemctl"

    local leftover="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$leftover/config"
    _HELIX_KNOWN_INSTALL_DIRS="$leftover"

    detect_pi_install_dir
    [ "$INSTALL_DIR" = "$KLIPPER_HOME/helixscreen" ]
}

@test "a user INSTALL_DIR beats an existing install and the ecosystem" {
    local existing="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$existing/bin"
    touch "$existing/bin/helix-screen"
    chmod +x "$existing/bin/helix-screen"
    _HELIX_KNOWN_INSTALL_DIRS="$existing"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    mkdir -p "$KLIPPER_HOME/klipper"
    _USER_INSTALL_DIR="/custom/path/helixscreen"
    INSTALL_DIR="/custom/path/helixscreen"

    detect_pi_install_dir
    [ "$INSTALL_DIR" = "/custom/path/helixscreen" ]
}
