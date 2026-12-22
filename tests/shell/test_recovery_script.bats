#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/lib/installer/recovery.sh and the table it installs from,
# assets/config/platform/klipper-recovery.sh: per-platform helix-recover.sh
# generation, installation, and the legacy [shell_command helix_recover]
# migration sweep.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_MOONRAKER_SOURCED _HELIX_RECOVERY_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/recovery.sh"

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export HELIX_RECOVERY_LIB="$WORKTREE_ROOT/assets/config/platform/klipper-recovery.sh"
    . "$HELIX_RECOVERY_LIB"
    mkdir -p "$INSTALL_DIR/bin"
}

# helix_recover_script_for_platform: per-platform body content

@test "helix_recover_script_for_platform restarts the services that platform runs, or emits nothing" {
    local key want w
    while IFS='|' read -r key want; do
        run helix_recover_script_for_platform "$key"
        [ "$status" -eq 0 ] || { echo "row: $key: status $status"; return 1; }
        if [ -z "$want" ]; then
            [ -z "$output" ] || { echo "row: $key: emitted a snippet"; return 1; }
            continue
        fi
        [ "${output%%$'\n'*}" = "#!/bin/sh" ] && echo "$output" | grep -q "^set -u" ||
            { echo "row: $key: no safety header"; return 1; }
        for w in ${want//;/ }; do
            echo "$output" | grep -q -- "${w//_+/ }" || { echo "row: $key: no '$w'"; return 1; }
        done
    done <<'ROWS'
k2|/etc/init.d/klipper_mcu_+restart;/etc/init.d/klipper_+restart
snapmaker-u1|/etc/init.d/S60klipper_+restart
k1|S57klipper_mcu_+restart;S55klipper_service_+restart
cc1|exec_+/etc/init.d/klipper_+restart
ad5m|/opt/config/mod/.shell/restart_klipper.sh;/etc/init.d/S55klipper_service;/root/printer_software/klipper/scripts/klipper-restart.sh;exit_+1
ad5x|restart_klipper.sh
ad5m-forgex|restart_klipper.sh
ad5m-kmod|restart_klipper.sh
ad5m-zmod|restart_klipper.sh
ad5x-forgex|restart_klipper.sh
pi|
pi32|
x86|
unknown|
|
ROWS
    [ "$(helix_recover_script_for_platform ad5m)" = "$(helix_recover_script_for_platform ad5x)" ]
}

# install_recovery_script: file write semantics

@test "install_recovery_script writes, rewrites and switches the script, and remove_recovery_script deletes it" {
    local script="$INSTALL_DIR/bin/helix-recover.sh" first
    install_recovery_script "$INSTALL_DIR" pi
    [ ! -f "$script" ]
    install_recovery_script "$INSTALL_DIR" k2
    [ -x "$script" ]
    grep -q "klipper_mcu" "$script"
    first=$(sha256sum "$script")
    install_recovery_script "$INSTALL_DIR" k2
    [ "$(sha256sum "$script")" = "$first" ]
    install_recovery_script "$INSTALL_DIR" snapmaker-u1
    grep -q "S60klipper" "$script"
    refute_grep "klipper_mcu" "$script"
    remove_recovery_script "$INSTALL_DIR"
    [ ! -f "$script" ]
    run remove_recovery_script "$INSTALL_DIR"
    [ "$status" -eq 0 ]
    run install_recovery_script "$INSTALL_DIR" ""
    [ "$status" -ne 0 ]
    [ ! -f "$script" ]
    run install_recovery_script "" snapmaker-u1
    [ "$status" -ne 0 ]
}

# remove_recovery_script

# remove_legacy_moonraker_block: migration sweep

@test "remove_legacy_moonraker_block strips dead [shell_command helix_recover] block" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    cat > "$conf" <<'EOF'
[server]
host: 0.0.0.0

[shell_command helix_recover]
command: /etc/init.d/klipper restart
timeout: 60
verbose: True

[update_manager helixscreen]
type: web
EOF

    remove_legacy_moonraker_block "$conf"

    # Block gone:
    refute grep -q "\[shell_command helix_recover\]" "$conf"
    refute grep -q "/etc/init.d/klipper restart" "$conf"
    # Surrounding sections preserved:
    grep -q "\[server\]" "$conf"
    grep -q "\[update_manager helixscreen\]" "$conf"
}

@test "remove_legacy_moonraker_block leaves a conf without the block, or no conf, alone" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf" before
    printf '[server]\nhost: 0.0.0.0\n' > "$conf"
    before=$(sha256sum "$conf")
    remove_legacy_moonraker_block "$conf"
    [ "$(sha256sum "$conf")" = "$before" ]
    run remove_legacy_moonraker_block "$BATS_TEST_TMPDIR/nonexistent.conf"
    [ "$status" -eq 0 ]
}
