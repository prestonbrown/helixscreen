#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for helix-launcher.sh exit-code handling and log timestamps.
#
# Three behaviors are covered:
#
#  1. Exit code 42 is helix-watchdog's kRestartLoopExitCode — a deliberate
#     "stop, this will not fix itself" signal. A 42 must not start a second
#     watchdog run on the fbdev rung, which is the exact opposite of the
#     constant's intent.
#
#  2. Every launcher log line carries a wall-clock timestamp. On platforms
#     where /var/log is tmpfs, launcher.log is often the ONLY surviving record
#     after a reboot; without a timestamp its lines cannot be correlated to a
#     Klipper macro, a print, or anything else on the machine.

#
#  3. Boot respawn: some firmwares (the Snapmaker U1 on Paxx Extended) SIGTERM
#     helix-screen once while booting, it _exit(0)s, and nothing supervises it.
#     A run shorter than HELIX_BOOT_RESPAWN_WINDOW is relaunched up to
#     HELIX_BOOT_RESPAWN_MAX times; the default MAX=0 never does.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LAUNCHER="$WORKTREE_ROOT/scripts/helix-launcher.sh"

setup() {
    load helpers

    mock_command_script "systemctl" 'exit 0'
    mock_command_script "killall" 'exit 0'
    mock_command_script "setterm" 'exit 0'

    export MOCK_INSTALL="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$MOCK_INSTALL/bin" "$MOCK_INSTALL/config"

    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"

    # No DRM card, so the launcher never probes the mock binaries for a rung.
    export HELIX_DRI_DIR="$BATS_TEST_TMPDIR/dri"
    mkdir -p "$HELIX_DRI_DIR"
}

# Extract _is_crash_exit() from the launcher and expose it to a POSIX sh probe,
# so the predicate is tested against the real source, not a copy.
_probe_is_crash_exit() {
    local code="$1"
    local probe="$BATS_TEST_TMPDIR/is_crash_probe.sh"
    {
        echo '#!/bin/sh'
        # sed range: the WATCHDOG_GIVE_UP_EXIT_CODE constant the predicate reads,
        # through the function's closing brace.
        sed -n '/^WATCHDOG_GIVE_UP_EXIT_CODE=/,/^}/p' "$LAUNCHER"
        echo 'if _is_crash_exit "$1"; then echo CRASH; else echo NOTCRASH; fi'
    } > "$probe"
    sh "$probe" "$code"
}

# Build an install with helix-screen and a watchdog. Watchdog exits with $1;
# each watchdog run appends to a log.
_install_with_watchdog() {
    local watchdog_exit="$1"

    cat > "$MOCK_INSTALL/bin/helix-watchdog" <<EOF
#!/bin/sh
echo "watchdog \$*" >> "$MOCK_INSTALL/runs.txt"
exit ${watchdog_exit}
EOF
    printf '#!/bin/sh\nexit 0\n' > "$MOCK_INSTALL/bin/helix-screen"
    chmod +x "$MOCK_INSTALL/bin/helix-watchdog" "$MOCK_INSTALL/bin/helix-screen"
    rm -f "$MOCK_INSTALL/runs.txt"
}

_watchdog_runs() {
    [ -f "$MOCK_INSTALL/runs.txt" ] && wc -l < "$MOCK_INSTALL/runs.txt" | tr -d ' ' || echo 0
}

# 42 is the watchdog's restart-loop surrender. Signals are named, since their
# numbers differ by architecture: USR1 has SIGBUS's MIPS number on ARM and x86.
@test "_is_crash_exit: crash signals and ordinary failures are retryable, the rest are not" {
    local code want
    while read -r code want; do
        case "$code" in [A-Z]*) code=$((128 + $(kill -l "$code"))) ;; esac
        run _probe_is_crash_exit "$code"
        [ "$output" = "$want" ] || fail "exit $code: $output"
    done <<'EOF'
42 NOTCRASH
ILL CRASH
TRAP CRASH
ABRT CRASH
BUS CRASH
FPE CRASH
SEGV CRASH
SYS CRASH
USR1 NOTCRASH
1 CRASH
3 CRASH
127 CRASH
0 NOTCRASH
129 NOTCRASH
130 NOTCRASH
137 NOTCRASH
143 NOTCRASH
EOF
}

@test "watchdog exit 42 does not trigger the fbdev fallback run" {
    _install_with_watchdog 42

    run env MOCK_INSTALL="$MOCK_INSTALL" HELIX_DISPLAY_BACKEND=drm \
        sh "$MOCK_INSTALL/bin/helix-launcher.sh"

    # Exactly one watchdog invocation: the fallback must not have been tried.
    [ "$(_watchdog_runs)" -eq 1 ]
    # And 42 propagates out unchanged so the service manager sees it.
    [ "$status" -eq 42 ]
}

@test "watchdog exit 139 (SEGV) still triggers the fbdev fallback run" {
    # Guard against over-correcting: the fallback path must survive.
    _install_with_watchdog 139

    run env MOCK_INSTALL="$MOCK_INSTALL" HELIX_DISPLAY_BACKEND=drm \
        sh "$MOCK_INSTALL/bin/helix-launcher.sh"

    [ "$(_watchdog_runs)" -eq 2 ]
}

@test "every launcher log line carries a timestamp" {
    _install_with_watchdog 0

    run env MOCK_INSTALL="$MOCK_INSTALL" sh "$MOCK_INSTALL/bin/helix-launcher.sh"

    # The launcher logs to stderr; bats folds it into $output.
    local launcher_lines
    launcher_lines=$(printf '%s\n' "$output" | grep 'helix-launcher' || true)
    [ -n "$launcher_lines" ]

    # Every one of them must start with a YYYY-MM-DD HH:MM:SS stamp.
    local untimestamped
    untimestamped=$(printf '%s\n' "$launcher_lines" \
        | grep -vE '^\[[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\] \[helix-launcher\]' \
        || true)
    if [ -n "$untimestamped" ]; then
        echo "untimestamped launcher log lines:" >&2
        printf '%s\n' "$untimestamped" >&2
        return 1
    fi
}

# Columns: respawn max, window, seconds helix-screen stays up, launches.
@test "respawn: only a boot-time exit is retried, up to HELIX_BOOT_RESPAWN_MAX" {
    local max window up want got
    while read -r max window up want; do
        rm -f "$MOCK_INSTALL/runs.txt"
        printf '#!/bin/sh\necho launch >> "%s/runs.txt"\nsleep %s\n' "$MOCK_INSTALL" "$up" \
            > "$MOCK_INSTALL/bin/helix-screen"
        chmod +x "$MOCK_INSTALL/bin/helix-screen"
        (
            [ "$max" = - ] || export HELIX_BOOT_RESPAWN_MAX="$max"
            HELIX_BOOT_RESPAWN_WINDOW="$window" HELIX_BOOT_RESPAWN_DELAY=0 \
                sh "$MOCK_INSTALL/bin/helix-launcher.sh" >/dev/null 2>&1
        ) || true
        got=$(_watchdog_runs)
        [ "$got" -eq "$want" ] || fail "max=$max window=$window up=${up}s: $got launches"
    done <<'EOF'
3 600 0 4
- 600 0 1
3 1 2 1
EOF
}
