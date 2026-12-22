#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for setup_config_symlink() and remove_config_symlink() in platform.sh
#
# New layout: real directory in printer_data/config/helixscreen/ with per-file
# symlinks from install_dir/config/ pointing into printer_data.
# Old layout (upgrade path): directory symlink printer_data/config/helixscreen → install_dir/config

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
    SUDO=""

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

# --- Happy path: fresh install ---

@test "fresh install moves every user config file into a real printer_data directory and links it" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    local pd="$KLIPPER_HOME/printer_data/config/helixscreen" f
    mkdir -p "$KLIPPER_HOME/printer_data/config" "$INSTALL_DIR/config"
    local files="settings.json helixscreen.env .disabled_services tool_spools.json"
    for f in $files; do echo "user $f" > "$INSTALL_DIR/config/$f"; done

    run setup_config_symlink
    [ "$status" -eq 0 ]

    [ -d "$pd" ]
    [ ! -L "$pd" ]
    for f in $files; do
        [ "$(cat "$pd/$f")" = "user $f" ] && [ "$(readlink "$INSTALL_DIR/config/$f")" = "$pd/$f" ] ||
            fail "not migrated and linked: $f"
    done
}

@test "creates symlink when file already exists in printer_data but not install dir" {
    # Simulates idempotent re-run after runtime-created file was written to printer_data
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    # Simulate tool_spools.json that was written by the app on first run
    echo '[]' > "$KLIPPER_HOME/printer_data/config/helixscreen/tool_spools.json"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    # Symlink should now be wired up (pd_file exists)
    [ -L "$INSTALL_DIR/config/tool_spools.json" ]
    [ "$(readlink "$INSTALL_DIR/config/tool_spools.json")" = "$KLIPPER_HOME/printer_data/config/helixscreen/tool_spools.json" ]
}

@test "does not delete config from install dir when cp to printer_data fails" {
    # Bug: silent cp failure followed by unconditional rm destroyed user config.
    # Fix: check cp return code; skip rm and symlink on failure.
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config"
    mkdir -p "$INSTALL_DIR/config"
    echo '{"important":true}' > "$INSTALL_DIR/config/settings.json"

    # Make pd_helix directory read-only so cp into it fails
    mkdir -p "$KLIPPER_HOME/printer_data/config/helixscreen"
    chmod 555 "$KLIPPER_HOME/printer_data/config/helixscreen"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    # Original must still be intact — must not have been deleted
    [ -f "$INSTALL_DIR/config/settings.json" ]
    [ "$(cat "$INSTALL_DIR/config/settings.json")" = '{"important":true}' ]

    # Dangling symlink must not have been created
    [ ! -L "$INSTALL_DIR/config/settings.json" ]

    chmod 755 "$KLIPPER_HOME/printer_data/config/helixscreen"
}

@test "a missing input skips the symlinks without failing" {
    local t="$BATS_TEST_TMPDIR" home inst
    mkdir -p "$t/home/printer_data/config" "$t/bare" "$t/inst/config" "$t/noconfig"
    while IFS='|' read -r home inst; do
        KLIPPER_HOME="${home:+$t/$home}" INSTALL_DIR="${inst:+$t/$inst}"
        run setup_config_symlink
        [ "$status" -eq 0 ] || fail "home=$home install=$inst: status $status"
        [ ! -e "$t/home/printer_data/config/helixscreen" ] && [ ! -e "$t/bare/printer_data" ] ||
            fail "home=$home install=$inst: created something"
    done <<'EOF'
|inst
home|
bare|inst
home|noconfig
EOF
}

# --- Upgrade from old layout (directory symlink) ---

@test "migrates from old directory symlink layout" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config"
    mkdir -p "$INSTALL_DIR/config"
    echo '{"upgraded":true}' > "$INSTALL_DIR/config/settings.json"
    echo 'LOG_LEVEL=debug' > "$INSTALL_DIR/config/helixscreen.env"

    # Create old-style directory symlink
    ln -s "$INSTALL_DIR/config" "$KLIPPER_HOME/printer_data/config/helixscreen"
    [ -L "$KLIPPER_HOME/printer_data/config/helixscreen" ]

    run setup_config_symlink
    [ "$status" -eq 0 ]

    # Old symlink should be gone, replaced by real directory
    [ ! -L "$KLIPPER_HOME/printer_data/config/helixscreen" ]
    [ -d "$KLIPPER_HOME/printer_data/config/helixscreen" ]

    # Files should be migrated to printer_data
    [ -f "$KLIPPER_HOME/printer_data/config/helixscreen/settings.json" ]
    [ "$(cat "$KLIPPER_HOME/printer_data/config/helixscreen/settings.json")" = '{"upgraded":true}' ]

    # Install dir should have symlinks pointing back
    [ -L "$INSTALL_DIR/config/settings.json" ]
}

# --- Idempotency ---

@test "does not overwrite existing file in printer_data during migration" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config/helixscreen"
    mkdir -p "$INSTALL_DIR/config"

    # File already in printer_data (user edited it via Fluidd)
    echo '{"from_fluidd":true}' > "$KLIPPER_HOME/printer_data/config/helixscreen/settings.json"
    # Old file still in install dir
    echo '{"from_install":true}' > "$INSTALL_DIR/config/settings.json"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    # printer_data file should NOT be overwritten
    [ "$(cat "$KLIPPER_HOME/printer_data/config/helixscreen/settings.json")" = '{"from_fluidd":true}' ]

    # Install dir file should be replaced with symlink
    [ -L "$INSTALL_DIR/config/settings.json" ]
}

@test "remove_config_symlink handles old directory symlink" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config"
    mkdir -p "$INSTALL_DIR/config"

    # Old-style directory symlink
    ln -s "$INSTALL_DIR/config" "$KLIPPER_HOME/printer_data/config/helixscreen"

    run remove_config_symlink
    [ "$status" -eq 0 ]

    # Old symlink removed
    [ ! -L "$KLIPPER_HOME/printer_data/config/helixscreen" ]
}

# --- Fresh-install marker interaction ---
#
# extract_release() leaves config/.helix-fresh-install when it kept the packaged
# config because no user config existed to restore. On Pi that verdict can be
# wrong: printer_data outlives the install dir, so a settings.json can still be
# sitting there when INSTALL_DIR is brand new.

@test "clears fresh-install marker when printer_data already holds a settings.json" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    # The user's real config, survivor of a previous install
    echo '{"user":true,"config_version":21}' \
        > "$KLIPPER_HOME/printer_data/config/helixscreen/settings.json"
    # What extract_release just laid down on a fresh install dir
    echo '{"preset":"k1"}' > "$INSTALL_DIR/config/settings.json"
    touch "$INSTALL_DIR/config/.helix-fresh-install"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    # The user's config wins, so the marker's premise was false and it must go.
    [ -L "$INSTALL_DIR/config/settings.json" ]
    grep -q '"user"' "$INSTALL_DIR/config/settings.json"
    [ ! -e "$INSTALL_DIR/config/.helix-fresh-install" ]
}

# The marker lives only inside INSTALL_DIR, so Moonraker's rmtree() takes it.
@test "a migrated packaged config keeps the fresh-install marker, a real file in the install dir" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    local pd="$KLIPPER_HOME/printer_data/config/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config" "$INSTALL_DIR/config"
    echo '{"preset":"k1"}' > "$INSTALL_DIR/config/settings.json"
    touch "$INSTALL_DIR/config/.helix-fresh-install"

    run setup_config_symlink
    [ "$status" -eq 0 ]

    grep -q '"preset"' "$pd/settings.json"
    [ -f "$INSTALL_DIR/config/.helix-fresh-install" ]
    [ ! -L "$INSTALL_DIR/config/.helix-fresh-install" ]
    [ ! -e "$pd/.helix-fresh-install" ]
}

# --- pin_env_file: the env file's owner/mode is stated, not inherited ---

@test "pin_env_file normalizes a group-writable env file behind a symlink to 0644 owned by KLIPPER_USER" {
    local install="$BATS_TEST_TMPDIR/helixscreen"
    local data="$BATS_TEST_TMPDIR/printer_data/config/helixscreen"
    mkdir -p "$install/config" "$data"
    printf 'HELIX_LOG_LEVEL=info\n' > "$data/helixscreen.env"
    chmod 0666 "$data/helixscreen.env"
    ln -s "$data/helixscreen.env" "$install/config/helixscreen.env"
    INSTALL_DIR="$install"
    KLIPPER_USER="$(id -un)"

    run pin_env_file
    [ "$status" -eq 0 ]

    # The pin lands on the printer_data real file the symlink points at, and
    # the symlink itself survives.
    [ "$(stat -c '%a' "$data/helixscreen.env")" = "644" ]
    [ "$(stat -c '%u' "$data/helixscreen.env")" = "$(id -u)" ]
    [ -L "$install/config/helixscreen.env" ]
}

# An install whose env file links into printer_data, KLIPPER_USER=$1, and a
# chown that only logs to $BATS_TEST_TMPDIR/chown.log.
stage_env_pin() {
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    PD="$BATS_TEST_TMPDIR/printer_data/config"
    DATA="$PD/helixscreen"
    KLIPPER_USER="$1"
    mkdir -p "$INSTALL_DIR/config" "$DATA" "$BATS_TEST_TMPDIR/fakebin"
    printf 'HELIX_LOG_LEVEL=info\n' > "$DATA/helixscreen.env"
    chmod 0775 "$DATA"
    ln -s "$DATA/helixscreen.env" "$INSTALL_DIR/config/helixscreen.env"
    printf '#!/bin/sh\necho "chown $*" >> "%s/chown.log"\n' "$BATS_TEST_TMPDIR" \
        > "$BATS_TEST_TMPDIR/fakebin/chown"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/chown"
}

@test "pin_env_file gives the printer_data directory and file to printer_data's owner, mode 755" {
    # The U1: the launcher and KLIPPER_USER are root, Moonraker saves as lava.
    stage_env_pin root
    local me group
    me=$(id -un)
    group=$(_resolve_primary_group "$me")

    PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" run pin_env_file
    [ "$status" -eq 0 ]
    [ "$(stat -c '%a' "$DATA")" = "755" ]
    grep -qxF "chown -h $me:$group $DATA" "$BATS_TEST_TMPDIR/chown.log"
    grep -qxF "chown -h $me:$group $DATA/helixscreen.env" "$BATS_TEST_TMPDIR/chown.log"
    refute_grep "root:" "$BATS_TEST_TMPDIR/chown.log"
}

@test "pin_env_file never follows a printer_data directory swapped for a symlink" {
    # The Klipper user can replace helixscreen/ with a link to a root directory
    # between readlink and the chown/chmod; both must then act on the link alone.
    stage_env_pin root
    local victim="$BATS_TEST_TMPDIR/victim"
    mv "$DATA" "$victim"
    ln -s "$victim" "$DATA"
    # readlink as it answered before the swap: the path inside printer_data.
    printf '#!/bin/sh\necho "%s/helixscreen.env"\n' "$DATA" > "$BATS_TEST_TMPDIR/fakebin/readlink"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/readlink"

    PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" run pin_env_file
    [ "$status" -eq 0 ]
    [ "$(ls -ld "$victim" | cut -c1-10)" = "drwxrwxr-x" ]
    grep -qF "chown -h " "$BATS_TEST_TMPDIR/chown.log"
    refute_grep "chown [^-]" "$BATS_TEST_TMPDIR/chown.log"
}

@test "pin_env_file leaves the printer_data directory to an app user that does not own it" {
    # settings.json shares the directory: an app running as another non-root
    # user may depend on its group write bit.
    stage_env_pin someone-else

    PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" run pin_env_file
    [ "$status" -eq 0 ]
    [ "$(ls -ld "$DATA" | cut -c1-10)" = "drwxrwxr-x" ]
    refute_grep "$DATA\$" "$BATS_TEST_TMPDIR/chown.log"
}

@test "pin_env_file without KLIPPER_USER pins the mode and leaves ownership alone" {
    local install="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$install/config"
    printf 'HELIX_LOG_LEVEL=info\n' > "$install/config/helixscreen.env"
    chmod 0666 "$install/config/helixscreen.env"
    INSTALL_DIR="$install"
    KLIPPER_USER=""

    run pin_env_file
    [ "$status" -eq 0 ]
    [ "$(stat -c '%a' "$install/config/helixscreen.env")" = "644" ]
}
