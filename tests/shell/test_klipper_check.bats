#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for check_klipper_ecosystem() in scripts/lib/installer/requirements.sh

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    # tty_confirm, which the prompt uses
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"

    # Override log stubs so we can assert on output
    log_error()   { echo "ERROR: $*"; }
    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_success() { echo "OK: $*"; }
    export -f log_error log_info log_warn log_success

    # Reset source guard
    unset _HELIX_REQUIREMENTS_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/requirements.sh"
    # Where the reachability probe finds Moonraker's URL, and how it asks.
    unset _HELIX_HOST_PROFILE_SOURCED _HELIX_PRINT_CONF_SOURCED _HELIX_MOONRAKER_SOURCED _HELIX_RELEASE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    export KLIPPER_HOME="$BATS_TEST_TMPDIR/home" HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc"
    mkdir -p "$HELIX_PROC_ROOT"
    unset MOONRAKER_URL
}

# Helper: write a ps mock that outputs the given file content
# Args: file containing ps output lines
setup_ps_mock() {
    local ps_file="$1"
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/ps" <<MOCK
#!/bin/sh
cat "$ps_file"
MOCK
    chmod +x "$BATS_TEST_TMPDIR/bin/ps"
}

# Helper: run check_klipper_ecosystem in a subshell with controlled ps/wget
# Args: platform, ps_content_file (empty keeps a ps the test mocked itself),
#       wget_exit_code (0=success)
run_klipper_check() {
    local platform="$1"
    local ps_file="$2"
    local wget_exit="${3:-0}"

    mkdir -p "$BATS_TEST_TMPDIR/bin"

    [ -z "$ps_file" ] || setup_ps_mock "$ps_file"

    # Mock wget
    printf '#!/bin/sh\nexit %d\n' "$wget_exit" > "$BATS_TEST_TMPDIR/bin/wget"
    chmod +x "$BATS_TEST_TMPDIR/bin/wget"

    # Hide curl so wget path is taken
    printf '#!/bin/sh\nexit 127\n' > "$BATS_TEST_TMPDIR/bin/curl"
    chmod +x "$BATS_TEST_TMPDIR/bin/curl"

    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"

    # No terminal to ask: helpers.bash points HELIX_TTY_DEVICE at nothing.
    run check_klipper_ecosystem "$platform"
}

# Fake a process under HELIX_PROC_ROOT running the given argv.
# Args: $1 = pid, $2.. = argv
mock_proc_cmdline() {
    local pid="$1"
    shift
    mkdir -p "$HELIX_PROC_ROOT/$pid"
    printf '%s\0' "$@" > "$HELIX_PROC_ROOT/$pid/cmdline"
}

# procps-ng ps: bare, it lists only the installer's own session; -e lists all.
# Args: $1 = file holding what `ps -e -o args` prints
mock_procps_ps() {
    mock_command_script ps "
case \"\$1\" in
    -e) cat '$1' ;;
    *) printf '  PID TTY          TIME CMD\\n 9001 pts/0    00:00:00 sh\\n' ;;
esac"
}

# A systemd host whose systemctl answers is-active from the units named in $1
# (space separated) and lists them for list-units.
mock_systemd_units() {
    INIT_SYSTEM=systemd
    mock_command_script systemctl "
active='$1'
case \"\$1\" in
    is-active)
        for u in \$active; do [ \"\$u\" = \"\$3\" ] && exit 0; done
        exit 3 ;;
    list-units)
        for u in \$active; do printf '%s loaded active running unit\\n' \"\$u\"; done ;;
esac
exit 0"
}

# Platform filtering

@test "check_klipper_ecosystem: skips on pi and pi32" {
    local p
    for p in pi pi32; do
        run check_klipper_ecosystem "$p"
        [ "$status" -eq 0 ] && [ -z "$output" ] || { echo "row: $p: $output"; return 1; }
    done
}

# Happy path: both services running and responsive

@test "check_klipper_ecosystem: passes when both klipper and moonraker running" {
    local ps_file="$BATS_TEST_TMPDIR/ps_output"
    cat > "$ps_file" <<'EOF'
  PID USER     COMMAND
  123 root     klippy/klippy.py
  456 root     moonraker/moonraker.py
EOF

    run_klipper_check "ad5m" "$ps_file" 0
    [ "$status" -eq 0 ]
    [[ "$output" == *"Klipper and Moonraker are running"* ]]
}

# Warning cases (non-interactive continues with warning)

@test "check_klipper_ecosystem: names the service that is not running and carries on" {
    local ps_file="$BATS_TEST_TMPDIR/ps_output" name running
    while IFS='|' read -r name running; do
        printf '  PID USER     COMMAND\n  123 root     %s\n' "$running" > "$ps_file"
        run_klipper_check "ad5m" "$ps_file" 0
        [ "$status" -eq 0 ] && [[ "$output" == *"$name does not appear to be running"* ]] &&
            [[ "$output" == *"Continuing installation"* ]] || { echo "row: $name: $output"; return 1; }
    done <<'ROWS'
Klipper|moonraker/moonraker.py
Moonraker|klippy/klippy.py
ROWS
}

@test "check_klipper_ecosystem: a silent Moonraker is probed on the port moonraker.conf names, else 7125" {
    local ps_file="$BATS_TEST_TMPDIR/ps_output" port
    printf '  PID USER     COMMAND\n  123 root     klippy/klippy.py\n  456 root     moonraker/moonraker.py\n' > "$ps_file"
    mkdir -p "$KLIPPER_HOME/printer_data/config"
    for port in 7125 80; do
        [ "$port" = 7125 ] || printf '[server]\nport: %s\n' "$port" > "$KLIPPER_HOME/printer_data/config/moonraker.conf"
        run_klipper_check "ad5m" "$ps_file" 1
        [ "$status" -eq 0 ] && [[ "$output" == *"not responding on http://127.0.0.1:$port"* ]] &&
            [[ "$output" == *"Continuing installation"* ]] || { echo "row: $port: $output"; return 1; }
    done
}

# The prompt reads the terminal device (tty_confirm); with none, it continues.
# test_installer_plan.bats drives the device and the dry-run skip.

# Hosts whose bare ps does not list every process

# Each source alone counts: systemd units (procps ps hides other sessions),
# `ps -e`, BusyBox `ps w` (which rejects -e), and /proc.
@test "check_klipper_ecosystem: finds Klipper and Moonraker from any one process source" {
    local k="/usr/share/klipper/klippy/klippy.py" m="/usr/share/moonraker/moonraker/moonraker.py" source
    printf 'python %s\npython %s\n' "$k" "$m" > "$BATS_TEST_TMPDIR/ps_all"
    for source in systemd "ps -e" "ps w" proc; do
        rm -rf "$HELIX_PROC_ROOT"/* "$BATS_TEST_TMPDIR/bin/ps" "$BATS_TEST_TMPDIR/bin/systemctl"
        INIT_SYSTEM=""
        mock_command_script ps "echo '  PID USER COMMAND'"
        case $source in
            systemd) mock_systemd_units "klipper.service moonraker.service" ;;
            "ps -e") mock_procps_ps "$BATS_TEST_TMPDIR/ps_all"; mock_systemd_units "" ;;
            "ps w") mock_command_script ps "case \"\$1\" in -e) exit 1 ;; w) cat '$BATS_TEST_TMPDIR/ps_all' ;; *) echo '  PID USER COMMAND' ;; esac" ;;
            proc) mock_proc_cmdline 123 python "$k"; mock_proc_cmdline 456 python "$m" ;;
        esac
        run_klipper_check "k2" "" 0
        [ "$status" -eq 0 ] && [[ "$output" == *"Klipper and Moonraker are running"* ]] ||
            { echo "row: $source: $output"; return 1; }
    done
}

@test "check_klipper_ecosystem: numbered systemd instances count, klipper-mcu does not" {
    mock_command_script ps "printf '  PID TTY          TIME CMD\\n 9001 pts/0    00:00:00 sh\\n'"
    mock_systemd_units "klipper-mcu.service moonraker-1.service"

    run_klipper_check "k2" "" 0
    [ "$status" -eq 0 ]
    contains "Klipper does not appear to be running" "$output"
    lacks "Moonraker does not appear to be running" "$output"
}

@test "check_klipper_ecosystem: nothing in /proc, ps or systemd -> warns about both" {
    mock_procps_ps /dev/null
    mock_systemd_units ""

    run_klipper_check "k2" "" 0
    [ "$status" -eq 0 ]
    contains "Klipper does not appear to be running" "$output"
    contains "Moonraker does not appear to be running" "$output"
}

# Processes that only name Klipper or Moonraker are neither

@test "check_klipper_ecosystem: a klippy.log tail, an editor, KlipperScreen and moonraker-obico in /proc -> warns about both" {
    mock_command_script ps "echo '  PID USER COMMAND'"
    mock_proc_cmdline 201 tail -f /usr/data/printer_data/logs/klippy.log
    mock_proc_cmdline 202 vi /usr/share/klipper/klippy/klippy.py
    mock_proc_cmdline 203 /usr/bin/python3 /home/pi/KlipperScreen/screen.py
    mock_proc_cmdline 204 /usr/bin/python3 -m moonraker_obico.app -c /home/pi/printer_data/config/moonraker-obico.cfg
    mock_proc_cmdline 205 /usr/bin/python3 /home/pi/moonraker-telegram-bot/bot/main.py

    run_klipper_check "k1" "" 0
    [ "$status" -eq 0 ]
    contains "Klipper does not appear to be running" "$output"
    contains "Moonraker does not appear to be running" "$output"
}

@test "check_klipper_ecosystem: the same processes in a ps listing -> warns about both" {
    local ps_file="$BATS_TEST_TMPDIR/ps_output"
    cat > "$ps_file" <<'EOF2'
  PID USER     COMMAND
  201 root     tail -f /usr/data/printer_data/logs/klippy.log
  203 root     /usr/bin/python3 /home/pi/KlipperScreen/screen.py
  204 root     /usr/bin/python3 -m moonraker_obico.app -c moonraker-obico.cfg
  205 root     /usr/bin/python3 /home/pi/moonraker-telegram-bot/bot/main.py
  206 root     klipper_mcu -w
EOF2

    run_klipper_check "ad5m" "$ps_file" 0
    [ "$status" -eq 0 ]
    contains "Klipper does not appear to be running" "$output"
    contains "Moonraker does not appear to be running" "$output"
}

# The HTTP probe follows the process probes
