#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests that the Sovol SV06 Ace stock touchscreen UI service `mksclient`
# is detected and disabled by stop_competing_uis() (GitHub #986).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Temporary install directory for the .disabled_services state file
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"

    export MOCK_ROOT="$BATS_TEST_TMPDIR/sovol"
    mkdir -p "$MOCK_ROOT/etc/init.d" \
             "$MOCK_ROOT/home/sovol/printer_data/build" \
             "$MOCK_ROOT/sys/class/gpio"

    # Stub functions referenced by stop_competing_uis() but not under test.
    detect_init_system() { INIT_SYSTEM="systemd"; }
    export -f detect_init_system
    INIT_SYSTEM="systemd"
    AD5M_FIRMWARE=""
    K1_FIRMWARE=""
    platform=""
    PREVIOUS_UI_SCRIPT=""
    SERVICE_NAME="helixscreen"

    local patched="$BATS_TEST_TMPDIR/competing_uis.sh"
    sed -e "s|/etc/init.d/|$MOCK_ROOT/etc/init.d/|g" \
        -e "s|/home/|$MOCK_ROOT/home/|g" \
        -e "s|/sys/class/gpio|$MOCK_ROOT/sys/class/gpio|g" \
        "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh" > "$patched"
    unset _HELIX_COMPETING_UIS_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$patched"
}

# Fake the stock mksclient binary as an executable file under the mocked /home.
write_mksclient() {
    local bin="$MOCK_ROOT/home/sovol/printer_data/build/mksclient"
    cat > "$bin" <<'EOF'
#!/bin/sh
echo "stock mksclient ui"
EOF
    chmod +x "$bin"
    echo "$bin"
}

@test "a Sovol host: mksclient is killed, parked and recorded, and the camera-light GPIO released" {
    local bin kill_log="$BATS_TEST_TMPDIR/kill.log" unexport="$MOCK_ROOT/sys/class/gpio/unexport"
    bin="$(write_mksclient)"
    mkdir -p "$MOCK_ROOT/sys/class/gpio/gpio67"
    : > "$unexport"
    local ctl="$BATS_TEST_TMPDIR/systemctl.log"
    mock_command_script "systemctl" "echo \"\$@\" >> \"$ctl\"; case \"\$1 \$2\" in 'is-active --quiet') [ \"\$3\" = mksclient ] ;; esac"
    kill_process_by_name() { echo "$1" >> "$BATS_TEST_TMPDIR/kill.log"; return 1; }
    export -f kill_process_by_name
    run stop_competing_uis
    [ "$status" -eq 0 ]
    [ ! -x "$bin" ]
    grep -qF "sysv-chmod:$bin" "$DISABLED_SERVICES_FILE"
    grep -qw "mksclient" "$kill_log"
    grep -qx "67" "$unexport"
    grep -q "stop mksclient" "$ctl"
    grep -q "disable mksclient" "$ctl"
    grep -qF "systemd-dropin:mksclient" "$DISABLED_SERVICES_FILE"
}
