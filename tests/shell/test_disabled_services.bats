#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for disabled service tracking and re-enablement
# Tests record_disabled_service() and reenable_disabled_services()

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Set up a temporary install directory
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"

    # Source modules (reset source guards)
    unset _HELIX_COMPETING_UIS_SOURCED
    unset _HELIX_SERVICE_SOURCED
    unset _HELIX_UNINSTALL_SOURCED

    # Stub out functions used by competing_uis.sh but not under test
    kill_process_by_name() { :; }
    export -f kill_process_by_name
    detect_init_system() { INIT_SYSTEM="systemd"; }
    export -f detect_init_system
    INIT_SYSTEM="systemd"
    AD5M_FIRMWARE=""
    PREVIOUS_UI_SCRIPT=""
    SERVICE_NAME="helixscreen"
    HELIX_INIT_SCRIPTS=""
    HELIX_INSTALL_DIRS="$INSTALL_DIR"
    HELIX_PROCESSES=""

    . "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh"
    # service.sh before uninstall.sh, the order every production entry
    # point uses: uninstall.sh's rc.common shebang checks call
    # is_rc_common_script from service.sh.
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
}

@test "record: each entry is written once under config/, and a prefix of one is its own entry" {
    rm -rf "$INSTALL_DIR/config"
    record_disabled_service systemd-dropin gdm3
    record_disabled_service systemd-dropin gdm
    record_disabled_service systemd-dropin gdm
    record_disabled_service sysv-chmod /etc/init.d/S40xorg
    [ "$(cat "$INSTALL_DIR/config/.disabled_services")" = "systemd-dropin:gdm3
systemd-dropin:gdm
sysv-chmod:/etc/init.d/S40xorg" ]
}

@test "reenable: every recorded entry is turned back on, past blanks, comments and a missing script" {
    local log="$BATS_TEST_TMPDIR/systemctl.log" script="$BATS_TEST_TMPDIR/S80klipperscreen"
    mock_command_script systemctl "echo \"\$@\" >> \"$log\""
    touch "$script"
    record_disabled_service sysv-chmod "$script"
    printf '# a comment\n\nsysv-chmod:/nonexistent/script\nsystemd:ServiceA\nsystemd:ServiceB\n' \
        >> "$DISABLED_SERVICES_FILE"

    run reenable_disabled_services
    [ "$status" -eq 0 ]
    [ -x "$script" ]
    grep -q "enable ServiceA" "$log"
    grep -q "enable ServiceB" "$log"
    refute_grep "comment\|nonexistent" "$log"
}

@test "reenable: a missing state file is not an error" {
    rm -f "$DISABLED_SERVICES_FILE"
    run reenable_disabled_services
    [ "$status" -eq 0 ]
}
