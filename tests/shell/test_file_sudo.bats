#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for file_sudo() helper and minimal-privilege file operations.
# Verifies that installer operations don't unnecessarily escalate to sudo,
# preventing root-owned config files in user-writable directories.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_MOONRAKER_SOURCED _HELIX_PLATFORM_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    # host_profile.sh: the mod-ownership guard the moonraker.sh writers below call
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"

    export SUDO="sudo"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export KLIPPER_HOME=""
    export PLATFORM=""

    mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/bin"
}

# SUDO="" means already root, so nothing escalates.
@test "file_sudo: SUDO only for a target this user cannot write" {
    local t="$BATS_TEST_TMPDIR/fs" sudo_is path want got
    mkdir -p "$t/ro_dir"
    echo content > "$t/writable"
    echo content > "$t/readonly"
    chmod 444 "$t/readonly"
    chmod 555 "$t/ro_dir"
    while IFS='|' read -r sudo_is path want; do
        SUDO="$sudo_is"
        got=$(file_sudo "$t/$path")
        [ "$got" = "$want" ] || fail "SUDO='$sudo_is' $path: got '$got'"
    done <<'EOF'
sudo|writable|
sudo|readonly|sudo
sudo|new_file|
sudo|ro_dir/new_file|sudo
|readonly|
EOF
    chmod 755 "$t/ro_dir"
}

@test "moonraker section add, asvc and remove work without sudo on user-writable files" {
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    local data="$KLIPPER_HOME/printer_data" conf="$KLIPPER_HOME/printer_data/config/moonraker.conf"
    mkdir -p "$data/config"
    printf '[server]\nhost: 0.0.0.0\n' > "$conf"
    printf "klipper\nmoonraker\n" > "$data/moonraker.asvc"
    MOONRAKER_CONF_PATHS="$conf"
    install_gnu_sed_shim
    mock_command_fail "sudo"

    add_update_manager_section "$conf"
    grep -q '^\[update_manager helixscreen\]' "$conf"
    [ -f "${conf}.bak.helixscreen" ]
    ensure_moonraker_asvc "$conf"
    grep -q '^helixscreen$' "$data/moonraker.asvc"
    remove_update_manager_section
    refute grep -q '^\[update_manager helixscreen\]' "$conf"
    grep -q '^\[server\]' "$conf"
}

@test "setup_config_symlink: makes a real directory without sudo, fresh or over an old symlink" {
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    local pd="$KLIPPER_HOME/printer_data/config/helixscreen" layout
    mkdir -p "$KLIPPER_HOME/printer_data/config" "$INSTALL_DIR/config"
    mock_command_fail "sudo"

    for layout in fresh old-symlink; do
        rm -rf "$pd"
        [ "$layout" = fresh ] || ln -s /old/wrong/path "$pd"
        run setup_config_symlink
        [ "$status" -eq 0 ] && [ -d "$pd" ] && [ ! -L "$pd" ] || fail "$layout: $output"
    done
}
