#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The QIDI stock screen unit is `makerbase-client` on firmware 1.1.x
# and `qidi-client` on 01.01.02+. These cover the name list plus the two shapes
# it cannot reach: a unit found by the QIDI path in its ExecStart, and the
# `QD_Q2/bin/client` binary whose basename is too generic for pidof.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"

    # Mock root mirroring a QIDI Q2: the stock UI binary under a Klipper user's
    # home, and both systemd unit directories the discovery scan reads.
    export MOCK_ROOT="$BATS_TEST_TMPDIR/qidi"
    mkdir -p "$MOCK_ROOT/etc/init.d" \
             "$MOCK_ROOT/etc/systemd/system" \
             "$MOCK_ROOT/lib/systemd/system" \
             "$MOCK_ROOT/home/mks/QD_Q2/bin" \
             "$MOCK_ROOT/home/qidi/QD_Q2/bin"

    detect_init_system() { INIT_SYSTEM="systemd"; }
    export -f detect_init_system
    INIT_SYSTEM="systemd"
    AD5M_FIRMWARE=""
    K1_FIRMWARE=""
    platform="pi"
    PREVIOUS_UI_SCRIPT=""
    SERVICE_NAME="helixscreen"

    # Source the production module with the absolute paths it hardcodes
    # redirected into MOCK_ROOT, so the real functions run against a fake root.
    local patched="$BATS_TEST_TMPDIR/competing_uis.sh"
    rewrite_into_mock_root "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh" "$patched"
    unset _HELIX_COMPETING_UIS_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$patched"

    kill_process_by_name() { return 1; }
    export -f kill_process_by_name
}

# Copy a script with the absolute paths it hardcodes redirected into MOCK_ROOT.
rewrite_into_mock_root() {
    sed -e "s|/etc/init.d/|$MOCK_ROOT/etc/init.d/|g" \
        -e "s|/etc/systemd/system|$MOCK_ROOT/etc/systemd/system|g" \
        -e "s|/lib/systemd/system|$MOCK_ROOT/lib/systemd/system|g" \
        -e "s|/home/|$MOCK_ROOT/home/|g" \
        "$1" > "$2"
}

# Run the shipped boot hook's platform_stop_competing_uis against the fake root.
run_qidi_boot_hook() {
    local hook="$BATS_TEST_TMPDIR/hooks-qidi.sh"
    rewrite_into_mock_root "$WORKTREE_ROOT/assets/config/platform/hooks-qidi.sh" "$hook"
    run sh -c '. "$1"; platform_stop_competing_uis' sh "$hook"
}

# The vendor units that sit beside the screen, with the entry points the
# matcher must tell apart from them. Writes them all and logs every systemctl
# call to $SYSTEMCTL_LOG (is-enabled answers $TUNING_STATE for makerbase-tuning).
SCREEN_UNITS="qd-screen.service qd-start.service qd-quoted.service"
SPARED_UNITS="makerbase-tuning.service client-helper.service start-backup.service"

write_screen_and_spared_units() {
    write_unit "qd-screen.service" "/home/mks/QD_Q2/bin/client --fullscreen" >/dev/null
    write_unit "qd-start.service" "bash /home/qidi/QD_Q2/bin/start.sh" >/dev/null
    write_unit "qd-quoted.service" '/bin/sh -c "/home/mks/QD_Q2/bin/client;sleep 1"' >/dev/null
    write_unit "makerbase-tuning.service" "bash /home/mks/QD_Q2/bin/tuning.sh" >/dev/null
    write_unit "client-helper.service" "/home/mks/QD_Q2/bin/client-helper" >/dev/null
    write_unit "start-backup.service" "bash /home/mks/QD_Q2/bin/start.sh.bak" >/dev/null
    SYSTEMCTL_LOG="$BATS_TEST_TMPDIR/systemctl.log"
    mock_command_script "systemctl" "echo \"\$@\" >> \"$SYSTEMCTL_LOG\"
[ \"\$1\" = is-enabled ] && echo \"\${TUNING_STATE:-enabled}\"
exit 0"
}

# Write the stock UI binary for one Klipper user, and echo its path.
write_qd_client() {
    local user="${1:-mks}"
    local bin="$MOCK_ROOT/home/$user/QD_Q2/bin/client"
    cat > "$bin" <<'EOF'
#!/bin/sh
echo "stock qidi ui"
EOF
    chmod +x "$bin"
    echo "$bin"
}

# Write a systemd unit whose ExecStart points at $2, and echo the unit name.
write_unit() {
    local name="$1" execstart="$2" dir="${3:-$MOCK_ROOT/etc/systemd/system}"
    cat > "$dir/$name" <<EOF
[Unit]
Description=fake unit

[Service]
ExecStart=$execstart
EOF
    echo "$name"
}

# --- the name list ---

# --- stop_qidi_competing_uis(): the QD_Q2 binary (firmware 1.1.x) ---

# The unit goes down first so nothing respawns the client, which is then killed
# by its path: "client" alone names too many processes.
@test "qidi handler: disables the unit, kills the client by path, then removes its +x, under either user home" {
    local user bin order="$BATS_TEST_TMPDIR/order.log"
    write_unit "makerbase-client.service" "bash /home/mks/QD_Q2/bin/start.sh" >/dev/null
    mock_command_script "systemctl" "echo \"systemctl \$@\" >> \"$order\"; exit 0"
    kill_process_by_path() { echo "kill $1" >> "$BATS_TEST_TMPDIR/order.log"; return 0; }
    export -f kill_process_by_path
    for user in mks qidi; do
        echo "row: $user"
        rm -f "$order"
        bin="$(write_qd_client "$user")"
        found_any=false
        run stop_qidi_competing_uis
        [ "$status" -eq 0 ] && [ ! -x "$bin" ] && grep -qF "sysv-chmod:$bin" "$DISABLED_SERVICES_FILE" ||
            { echo "row: $user: binary not parked: $output"; return 1; }
        grep -qxF "kill $bin" "$order" || { echo "row: $user: not killed by path: $(cat "$order")"; return 1; }
        grep -qF "systemctl disable makerbase-client.service" "$order"
        [ "$(grep -n '^systemctl ' "$order" | head -1 | cut -d: -f1)" -lt \
            "$(grep -n '^kill ' "$order" | head -1 | cut -d: -f1)" ] || { echo "row: $user: killed first"; return 1; }
        rm -f "$bin"
    done
}

# --- stop_qidi_competing_uis(): unit discovery by ExecStart ---

# Stopped: stock names, the Plus 5 start script, a renamed unit, /lib and odd
# case. Spared: tuning, helpers and backups, and anything outside bin/.
@test "qidi handler: disables screen units by ExecStart and spares tuning and look-alikes" {
    write_screen_and_spared_units
    write_unit "qidi-client.service" "bash /home/qidi/QIDI_Client/bin/start.sh" >/dev/null
    write_unit "qidiclient.service" "/usr/bin/qidiclient" "$MOCK_ROOT/lib/systemd/system" >/dev/null
    write_unit "Qidi-client.service" "/usr/bin/Qidi-client" >/dev/null
    write_unit "qidi-client-helper.service" "/home/qidi/QIDI_Client/bin/start.sh.bak" >/dev/null
    write_unit "makerbase-wlan0.service" "/home/mks/QD_Q2/net/wpa_helper.sh" >/dev/null
    found_any=false
    run stop_qidi_competing_uis
    [ "$status" -eq 0 ]
    local unit
    for unit in $SCREEN_UNITS qidi-client.service qidiclient.service Qidi-client.service; do
        grep -qx "stop $unit" "$SYSTEMCTL_LOG" && grep -qx "disable $unit" "$SYSTEMCTL_LOG" &&
            grep -qF "systemd-dropin:$unit" "$DISABLED_SERVICES_FILE" || { echo "row: $unit: left on"; return 1; }
    done
    for unit in $SPARED_UNITS qidi-client-helper.service makerbase-wlan0.service; do
        ! grep -qF "$unit" "$SYSTEMCTL_LOG" && ! grep -qF "$unit" "$DISABLED_SERVICES_FILE" ||
            { echo "row: $unit: touched"; return 1; }
    done
}


@test "qidi handler: never touches the helixscreen unit" {
    local systemctl_log="$BATS_TEST_TMPDIR/systemctl.log"
    # Our own unit can name the stock client, so only its unit name spares it.
    local exec_start="/home/mks/helixscreen/bin/helix-launcher.sh --stock-ui=/home/mks/QD_Q2/bin/client"
    echo "$exec_start" | grep -qiE "$QIDI_STOCK_UI_EXEC_PATTERN"
    write_unit "helixscreen.service" "$exec_start" >/dev/null
    mock_command_script "systemctl" "echo \"\$@\" >> \"$systemctl_log\"; exit 0"

    found_any=false
    run stop_qidi_competing_uis
    [ "$status" -eq 0 ]

    [ ! -f "$systemctl_log" ] || refute_grep "helixscreen" "$systemctl_log"
    [ ! -f "$DISABLED_SERVICES_FILE" ] || refute_grep "helixscreen" "$DISABLED_SERVICES_FILE"
}

@test "qidi handler: a host with no QIDI markers keeps its binary and units, with no warning" {
    local decoy="$MOCK_ROOT/home/pi/printer_data/client" log="$BATS_TEST_TMPDIR/systemctl.log"
    mkdir -p "$(dirname "$decoy")"
    echo '#!/bin/sh' > "$decoy"
    chmod +x "$decoy"
    capture_logs
    mock_command_script "systemctl" "echo \"\$@\" >> \"$log\"; exit 0"
    found_any=false
    run stop_qidi_competing_uis
    [ "$status" -eq 0 ]
    [ -x "$decoy" ]
    [ ! -f "$log" ] || refute_grep "disable" "$log"
    [ ! -f "$DISABLED_SERVICES_FILE" ]
    [ ! -f "$BATS_TEST_TMPDIR/log" ] || refute_grep "QIDI Studio" "$BATS_TEST_TMPDIR/log"
}

# --- the boot hook ---

@test "qidi boot hook: stops screen units and spares tuning and look-alikes" {
    write_screen_and_spared_units
    write_unit "qidi-client.service" "bash /home/qidi/QIDI_Client/bin/start.sh" >/dev/null
    run_qidi_boot_hook
    [ "$status" -eq 0 ]
    local unit
    for unit in $SCREEN_UNITS qidi-client.service; do
        grep -qx "stop $unit" "$SYSTEMCTL_LOG" && grep -qx "disable $unit" "$SYSTEMCTL_LOG" ||
            { echo "row: $unit: left on"; return 1; }
    done
    for unit in $SPARED_UNITS; do
        echo "row: $unit"
        refute_grep "^\(stop\|disable\) $unit" "$SYSTEMCTL_LOG"
    done
}

@test "qidi boot hook: re-enables a disabled makerbase-tuning once per install, and leaves an enabled one" {
    local log="$BATS_TEST_TMPDIR/systemctl.log"
    write_unit "makerbase-tuning.service" "bash /home/mks/QD_Q2/bin/tuning.sh" >/dev/null
    mock_command_script "systemctl" "echo \"\$@\" >> \"$log\"
[ \"\$1\" = is-enabled ] && echo \"\${TUNING_STATE:-enabled}\"
exit 0"
    run_qidi_boot_hook
    [ "$status" -eq 0 ]
    refute_grep "enable --now" "$log"
    rm -f "$INSTALL_DIR/config/.qidi_spared_units_restored"
    TUNING_STATE=disabled run_qidi_boot_hook
    [ "$status" -eq 0 ]
    grep -qx "enable --now makerbase-tuning.service" "$log"
    [ -e "$INSTALL_DIR/config/.qidi_spared_units_restored" ]
    : > "$log"
    TUNING_STATE=disabled run_qidi_boot_hook
    [ "$status" -eq 0 ]
    refute_grep "makerbase-tuning" "$log"
}

# --- ordering: the unit goes down before the binary ---

# --- the empty-sweep report ---
#
# log_warn is a no-op stub from helpers, so these capture it locally to assert
# which arm ran.

capture_logs() {
    log_warn() { echo "WARN $*" >> "$BATS_TEST_TMPDIR/log"; }
    log_info() { echo "INFO $*" >> "$BATS_TEST_TMPDIR/log"; }
    export -f log_warn log_info
}

@test "empty sweep warns where a stock screen is expected, and only informs on a generic pi" {
    mock_command_script "systemctl" "exit 1"
    capture_logs
    local name qidi plat want
    while IFS='|' read -r name qidi plat want; do
        echo "row: $name"
        rm -f "$BATS_TEST_TMPDIR/log"
        eval "_is_qidi_class_sbc() { return $qidi; }"
        export -f _is_qidi_class_sbc
        platform="$plat"
        run stop_competing_uis
        [ "$status" -eq 0 ] && grep -q "^$want No competing UIs found" "$BATS_TEST_TMPDIR/log" ||
            { echo "row: $name: $(cat "$BATS_TEST_TMPDIR/log")"; return 1; }
        [ "$want" = WARN ] || refute_grep "WARN" "$BATS_TEST_TMPDIR/log"
    done <<'ROWS'
QIDI-class host|0|pi|WARN
vendor firmware|1|k1|WARN
generic pi|1|pi|INFO
ROWS
}

# --- the stock client carries more than the screen ---

# --- wiring ---
