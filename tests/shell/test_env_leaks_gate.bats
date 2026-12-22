#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_env_leaks.py: a test case that leaves an
# environment variable or the working directory changed for later cases is
# reported by the isolation listener, and the gate fails on that report. The
# listener's queue and thread reports belong to other gates, and a log without
# Catch2's summary is a run that cannot be trusted.

GATE="scripts/check_env_leaks.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    load helpers
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/logs"
    rm -rf "$WORK"
    mkdir -p "$WORK"
    LOG="$WORK/run.log"
    : > "$LOG"
}

# Appends $1 to the log and runs the gate on it.
line() {
    printf '%s\n' "$1" >> "$LOG"
    run python3 "$REPO_ROOT/$GATE" "$LOG"
}

summary() {
    line 'All tests passed (12 assertions in 3 test cases)'
}

@test "a case that leaves an environment variable changed fails the gate" {
    line '[ISOLATION-LEAK] test "reads a saved host" did not restore: HOME (auto-healed)'
    summary
    [ "$status" -eq 1 ]
    contains "reads a saved host left changed: HOME" "$output"
}

@test "a cut log that holds no report is not trusted" {
    line 'a shard killed before its summary'
    [ "$status" -eq 2 ]
    contains "no Catch2 summary" "$output"
    lacks "left changed" "$output"
}

