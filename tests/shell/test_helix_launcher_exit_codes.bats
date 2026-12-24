#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# helix-launcher.sh exit codes and log timestamps. 42 is the watchdog's
# restart-loop surrender and must not start a second run on fbdev. Some
# firmwares SIGTERM helix-screen once while booting, so a short run can be
# relaunched, off by default.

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

# Signals are named: their numbers differ by architecture.
@test "_is_crash_exit: crash signals and ordinary failures are retryable, the rest are not" {
    local code want
    while read -r code want; do
        case "$code" in [A-Z]*) code=$((128 + $(kill -l "$code"))) ;; esac
        run _probe_is_crash_exit "$code"
        [ "$output" = "$want" ] || fail "exit $code: $output"
    done <<'EOF'
42 NOTCRASH
ILL CRASH
ABRT CRASH
BUS CRASH
SEGV CRASH
USR1 NOTCRASH
1 CRASH
127 CRASH
0 NOTCRASH
129 NOTCRASH
137 NOTCRASH
143 NOTCRASH
EOF
}

@test "watchdog exit 42 is passed out with no fbdev retry, a crash is retried" {
    local code runs status_want
    while read -r code runs status_want; do
        _install_with_watchdog "$code"
        run env MOCK_INSTALL="$MOCK_INSTALL" HELIX_DISPLAY_BACKEND=drm \
            sh "$MOCK_INSTALL/bin/helix-launcher.sh"
        [ "$(_watchdog_runs)" -eq "$runs" ] || fail "exit $code: $(_watchdog_runs) runs"
        [ "$status_want" = - ] || [ "$status" -eq "$status_want" ] || fail "exit $code: status $status"
    done <<'EOF'
42 1 42
139 2 -
EOF
}

# /var/log is tmpfs on some platforms, so launcher.log is all that survives.
@test "every launcher log line carries a timestamp" {
    _install_with_watchdog 0
    run env MOCK_INSTALL="$MOCK_INSTALL" sh "$MOCK_INSTALL/bin/helix-launcher.sh"
    local lines bad
    lines=$(printf '%s\n' "$output" | grep 'helix-launcher') || fail "no launcher lines: $output"
    bad=$(printf '%s\n' "$lines" |
        grep -vE '^\[[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\] \[helix-launcher\]') || true
    [ -z "$bad" ] || fail "untimestamped: $bad"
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
