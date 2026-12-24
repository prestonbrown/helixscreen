#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A co-hosted UI (Klipper on this board) gets renice +10 and an OOM score that
# makes the kernel kill it rather than Klipper; a standalone display gets neither.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LAUNCHER="$WORKTREE_ROOT/scripts/helix-launcher.sh"

setup() {
    load helpers
    # The launcher's killall is not scoped to this test.
    mock_command_script "killall" 'exit 0'

    # The shipped co-host function, extracted.
    awk '/^helix_klipper_co_hosted\(\)/,/^}/' "$LAUNCHER" \
        > "$BATS_TEST_TMPDIR/co_hosted.sh"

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

# A never-matching pgrep, so a regression to pgrep cannot pass by finding the
# developer's own Klipper.
run_co_hosted() {
    local stubs="$BATS_TEST_TMPDIR/stubs"
    mkdir -p "$stubs"
    printf '#!/bin/sh\nexit 1\n' > "$stubs/pgrep"
    chmod +x "$stubs/pgrep"
    run env "PATH=$stubs:$PATH" "HELIX_PROC_ROOT=$FAKE_PROC" "$(command -v sh)" -c \
        ". '$BATS_TEST_TMPDIR/co_hosted.sh' && helix_klipper_co_hosted"
}

# Real sockets on the test host would defeat the "no co-host" rows.
real_klipper_sockets() {
    [ -S /tmp/klippy_uds ] || [ -S /tmp/moonraker.sock ] || [ -S /run/moonraker.sock ] \
        || [ -S /tmp/uds ]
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

    real_klipper_sockets && return 0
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
- 300
EOF
}

# Rows: verdict, then one process's argv; "-" is an empty /proc, "vanished" an
# unreadable cmdline. A kiosk's --moonraker URL does not count.
@test "co-host detection: which cmdlines in /proc mean Klipper or Moonraker is here" {
    local want argv got
    while read -r want argv; do
        rm -rf "$FAKE_PROC"/*
        case "$argv" in
            -) ;;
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
yes /usr/bin/python3 -m moonraker.moonraker -d /etc/klipper
yes /usr/bin/rusticc
yes /usr/bin/moonruster -d /etc/klipper
no /usr/bin/tail -f /var/log/rusticc.log
no /opt/helixscreen/bin/helix-screen --moonraker ws://192.168.1.50:7125
no -
no vanished
EOF
}
