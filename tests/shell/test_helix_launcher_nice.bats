#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for helix-launcher.sh co-host detection and the two resource decisions
# gated on it:
# - renice +10, so Klipper's control loop keeps CPU headroom.
# - HELIX_OOM_SCORE_ADJ, exported for helix-screen to apply to itself so the
#   kernel kills the UI (which helix-watchdog restarts) rather than Klipper
#   (which cannot be restarted mid-print).
#
# Both are skipped on a standalone display (remote-display SonicPad, dev
# workstation, kiosk pointed at a network printer).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LAUNCHER="$WORKTREE_ROOT/scripts/helix-launcher.sh"

setup() {
    load helpers
    # helix-launcher.sh runs `killall helix-watchdog helix-screen ...`, which is
    # not scoped to this test. bats runs FILES in parallel, so an unmocked run
    # reaches across and kills the long-lived instance test_headless_display.bats
    # is driving - it dies cleanly mid-startup and that test fails for no reason
    # of its own.
    mock_command_script "killall" 'exit 0'

    # Extract the helix_klipper_co_hosted function from the launcher into a
    # standalone snippet we can source. Range: from the function header to
    # the next line starting with '}'.
    awk '/^helix_klipper_co_hosted\(\)/,/^}/' "$LAUNCHER" \
        > "$BATS_TEST_TMPDIR/co_hosted.sh"

    # Sanity: the snippet must contain the function body, not be empty.
    [ -s "$BATS_TEST_TMPDIR/co_hosted.sh" ]
    grep -q '^}' "$BATS_TEST_TMPDIR/co_hosted.sh"

    FAKE_PROC="$BATS_TEST_TMPDIR/proc"
    mkdir -p "$FAKE_PROC"
}

# Create a fake /proc/<pid>/cmdline with NUL-separated argv, like the kernel.
# Usage: make_proc_entry <pid> <argv0> [argv1 ...]
make_proc_entry() {
    local pid="$1"
    shift
    mkdir -p "$FAKE_PROC/$pid"
    printf '%s\0' "$@" > "$FAKE_PROC/$pid/cmdline"
}

# Run the extracted predicate against the fake proc tree.
#
# A never-matching pgrep is put FIRST on PATH rather than emptying PATH: the
# scan legitimately needs `tr` (a BusyBox applet, present on every target), but
# a regression back to pgrep must not be able to pass by finding the
# developer's own running Klipper via the real /proc.
run_co_hosted() {
    local stubs="$BATS_TEST_TMPDIR/stubs"
    mkdir -p "$stubs"
    printf '#!/bin/sh\nexit 1\n' > "$stubs/pgrep"
    chmod +x "$stubs/pgrep"
    run env "PATH=$stubs:$PATH" "HELIX_PROC_ROOT=$FAKE_PROC" "$(command -v sh)" -c \
        ". '$BATS_TEST_TMPDIR/co_hosted.sh' && helix_klipper_co_hosted"
}

# Real Klipper/Moonraker on the test host would defeat the "no co-host"
# assertions via the socket fallback.
real_klipper_sockets() {
    [ -S /tmp/klippy_uds ] || [ -S /tmp/moonraker.sock ] || [ -S /run/moonraker.sock ] \
        || [ -S /tmp/uds ]
}

skip_if_real_klipper_sockets() {
    ! real_klipper_sockets || skip "real Klipper/Moonraker sockets present on this host"
}

# The sockets are fixed host paths a test cannot create, and the /proc default
# is what a device runs with.
@test "co-host detection keeps its socket fallbacks and reads /proc by default" {
    local want
    for want in '[ -S /tmp/klippy_uds ]' '[ -S /tmp/moonraker.sock ]' '[ -S /run/moonraker.sock ]' \
        '[ -S /tmp/uds ]' ': "${HELIX_PROC_ROOT:=/proc}"'; do
        grep -qF -- "$want" "$LAUNCHER" || fail "launcher lacks: $want"
    done
}

# Runs the real launcher in a mock install on a 112 MB board, with env settings
# from the arguments. Klipper appears in the fake /proc only when
# platform_pre_start runs, so a check made before the hook finds nothing.
run_launcher_resources() {
    local inst="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$inst/bin" "$inst/platform" "$BATS_TEST_TMPDIR/dri" "$BATS_TEST_TMPDIR/vt"
    rm -rf "$FAKE_PROC"/* "$BATS_TEST_TMPDIR/renice" "$BATS_TEST_TMPDIR/oom"
    cp "$LAUNCHER" "$inst/bin/helix-launcher.sh"
    printf '#!/bin/sh\n[ "$1" = --probe-egl ] && exit 1\necho "${HELIX_OOM_SCORE_ADJ-unset}" > "%s/oom"\n' \
        "$BATS_TEST_TMPDIR" > "$inst/bin/helix-screen"
    chmod +x "$inst/bin/helix-screen"
    printf 'platform_pre_start() {\n mkdir -p "%s/101"\n printf "%%s\\0" /usr/bin/python3 /opt/%s > "%s/101/cmdline"\n}\n' \
        "$FAKE_PROC" "${KLIPPY:-klipper/klippy/klippy.py}" "$FAKE_PROC" > "$inst/platform/hooks.sh"
    echo 'MemTotal: 112640 kB' > "$BATS_TEST_TMPDIR/meminfo"
    mock_command_script systemctl 'exit 0'
    mock_command_script setterm 'exit 0'
    mock_command_script pgrep 'exit 1'
    mock_command_script renice "echo \"\$1\" > '$BATS_TEST_TMPDIR/renice'"
    run env -u HELIX_NICE -u HELIX_OOM_SCORE_ADJ "$@" HELIX_PROC_ROOT="$FAKE_PROC" \
        HELIX_MEMINFO_FILE="$BATS_TEST_TMPDIR/meminfo" HELIX_DRI_DIR="$BATS_TEST_TMPDIR/dri" \
        HELIX_VTCONSOLE_DIR="$BATS_TEST_TMPDIR/vt" sh "$inst/bin/helix-launcher.sh"
}

@test "co-hosted: the launcher renices and hands helix-screen its oom score, logged with RAM" {
    run_launcher_resources
    [ "$(cat "$BATS_TEST_TMPDIR/renice")" = 10 ] || fail "$output"
    [ "$(cat "$BATS_TEST_TMPDIR/oom")" = 300 ] || fail "$output"
    contains "oom_score_adj +300 (MemTotal 112640 kB)" "$output"

    run_launcher_resources HELIX_NICE=0 HELIX_OOM_SCORE_ADJ=0
    [ ! -e "$BATS_TEST_TMPDIR/renice" ]
    [ "$(cat "$BATS_TEST_TMPDIR/oom")" = 0 ] || [ "$(cat "$BATS_TEST_TMPDIR/oom")" = unset ]
    contains "oom_score_adj 0 (MemTotal 112640 kB)" "$output"
}

@test "standalone display: no renice and no oom score" {
    skip_if_real_klipper_sockets
    KLIPPY=other.py run_launcher_resources
    [ ! -e "$BATS_TEST_TMPDIR/renice" ]
    [ "$(cat "$BATS_TEST_TMPDIR/oom")" = unset ]
}

# Run the launcher's RAM helpers against a fake /proc/meminfo reporting
# MemTotal $1 kB ("" for a file with no MemTotal line).
run_default_oom_adj() {
    awk '/^helix_mem_total_kb\(\)/,/^}/; /^helix_default_oom_score_adj\(\)/,/^}/' "$LAUNCHER" \
        > "$BATS_TEST_TMPDIR/oom_adj.sh"
    grep -q '^helix_default_oom_score_adj()' "$BATS_TEST_TMPDIR/oom_adj.sh"
    if [ -n "$1" ]; then
        printf 'MemTotal:       %s kB\nMemFree:          1000 kB\n' "$1" > "$BATS_TEST_TMPDIR/meminfo"
    else
        printf 'MemFree:          1000 kB\n' > "$BATS_TEST_TMPDIR/meminfo"
    fi
    run env "HELIX_MEMINFO_FILE=$BATS_TEST_TMPDIR/meminfo" "$(command -v sh)" -c \
        ". '$BATS_TEST_TMPDIR/oom_adj.sh' && helix_default_oom_score_adj \"\$(helix_mem_total_kb)\""
}

@test "default oom_score_adj follows RAM: +300 below 512 MB or unknown, +100 from there" {
    local kb want
    while read -r kb want; do
        run_default_oom_adj "${kb#-}"
        [ "$status" -eq 0 ] && [ "$output" = "$want" ] || fail "MemTotal $kb: $output, want $want"
    done <<'EOF'
112640 300
524287 300
524288 100
984740 100
- 300
EOF
}

@test "launcher never writes oom_score_adj itself" {
    # oom_score_adj is inherited across fork and preserved across exec. Applying
    # it in the launcher would also mark this shell and helix-watchdog, and
    # killing the watchdog is what stops helix-screen from coming back.
    # helix-screen must apply it to /proc/self instead.
    ! grep -qE '>[[:space:]]*/proc/(self|\$\$)/oom_score_adj' "$LAUNCHER"
}

# Each row: verdict, then one process's argv. "-" is an empty /proc; "kernel" an
# empty cmdline; "vanished" one that cannot be read, beside an unrelated process.
# A kiosk's --moonraker URL must not count: that is the case to leave alone.
@test "co-host detection: which cmdlines in /proc mean Klipper or Moonraker is here" {
    local want argv got
    while read -r want argv; do
        rm -rf "$FAKE_PROC"/*
        case "$argv" in
            -) ;;
            kernel) mkdir "$FAKE_PROC/501"; : > "$FAKE_PROC/501/cmdline" ;;
            vanished) mkdir "$FAKE_PROC/401"; : > "$FAKE_PROC/401/cmdline"
                chmod 000 "$FAKE_PROC/401/cmdline"
                make_proc_entry 402 /sbin/init ;;
            *) make_proc_entry 101 $argv ;;
        esac
        [ "$want" = no ] && real_klipper_sockets && continue
        run_co_hosted
        [ "$status" -eq 0 ] && got=yes || got=no
        [ "$got" = "$want" ] || fail "[$argv]: $got, want $want"
    done <<'EOF'
yes /opt/Python-3.7.11/bin/python3.7 /opt/klipper/klippy/klippy.py /opt/config/printer.cfg -a /tmp/uds
yes /root/moonraker-env/bin/python3 /root/moonraker-env/moonraker/moonraker.py -d /root/printer_data
yes /usr/bin/python3 -X no_debug_ranges -m moonraker.moonraker -d /etc/klipper
yes /usr/bin/rusticc
yes /usr/bin/moonruster -d /etc/klipper
yes rusticc
no /usr/bin/tail -f /var/log/rusticc.log
no /usr/sbin/dropbear -F -p 22
no /opt/helixscreen/bin/helix-screen --moonraker ws://192.168.1.50:7125
no -
no vanished
no kernel
EOF
}
