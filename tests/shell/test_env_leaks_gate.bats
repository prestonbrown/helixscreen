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

@test "every variable is named, and a comma in a case name is kept" {
    line '[ISOLATION-LEAK] test "a, b and c" did not restore: HOME, LANG, LC_ALL (auto-healed)'
    summary
    [ "$status" -eq 1 ]
    contains "a, b and c left changed: HOME, LANG, LC_ALL" "$output"
    contains "1 case(s)" "$output"
}

@test "a case that leaves the working directory changed fails the gate" {
    line '[ISOLATION-LEAK] test "chdir and forget" did not restore cwd: "/a" -> "/b" (auto-healed)'
    summary
    [ "$status" -eq 1 ]
    contains 'chdir and forget left changed: cwd' "$output"
}

@test "the count is of cases, across every log given" {
    line '[ISOLATION-LEAK] test "first" did not restore: A (auto-healed)'
    line '[ISOLATION-LEAK] test "second" did not restore: B (auto-healed)'
    summary
    printf 'All tests passed\n[ISOLATION-LEAK] test "third" did not restore: C (auto-healed)\n' \
        > "$WORK/shard-2.log"
    run python3 "$REPO_ROOT/$GATE" "$LOG" "$WORK/shard-2.log"
    [ "$status" -eq 1 ]
    contains "3 case(s)" "$output"
    contains "third left changed: C" "$output"
}

@test "a clean run passes" {
    summary
    [ "$status" -eq 0 ] || fail "$output"
    contains "no case left an environment variable" "$output"
}

@test "the queue and thread reports of the listener are not environment leaks" {
    line '[ISOLATION-LEAK] test "queue" left 2 queued UpdateQueue callback(s); discarded. Producers: <untagged> x2'
    line '[ISOLATION-LEAK] test "threads" leaked 1 thread(s): 3 -> 4, new: helix-tests[futex_wait]'
    summary
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a report quoted inside a line that is not the listener's is not read" {
    line 'spdlog said: [ISOLATION-LEAK] test "x" did not restore: HOME (auto-healed) in a message'
    summary
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a cut log that holds a report is a leak, and says it is cut" {
    line '[ISOLATION-LEAK] test "cut short" did not restore: X (auto-healed)'
    [ "$status" -eq 1 ]
    contains "cut short left changed: X" "$output"
    contains "no Catch2 summary" "$output"
}

@test "a cut log that holds no report is not trusted" {
    line 'a shard killed before its summary'
    [ "$status" -eq 2 ]
    contains "no Catch2 summary" "$output"
    lacks "left changed" "$output"
}

@test "an empty log is not a clean run" {
    run python3 "$REPO_ROOT/$GATE" "$LOG"
    [ "$status" -eq 2 ]
    contains "no Catch2 summary" "$output"
}

@test "Catch2's own count line is a summary too" {
    line 'test cases: 12 | 12 passed | 0 failed'
    [ "$status" -eq 0 ] || fail "$output"
}

@test "the log can come from stdin" {
    printf 'All tests passed\n[ISOLATION-LEAK] test "piped" did not restore: Y (auto-healed)\n' \
        > "$WORK/in.log"
    run python3 "$REPO_ROOT/$GATE" - < "$WORK/in.log"
    [ "$status" -eq 1 ]
    contains "piped left changed: Y" "$output"
}

@test "the sweep runs it over its shard logs, and ENV_LEAK_GATE=0 is the way off" {
    run grep -c 'scripts/check_env_leaks.py' mk/tests.mk
    [ "$output" -ge 1 ]
    run grep -q 'ENV_LEAK_GATE ?= 1' mk/tests.mk
    [ "$status" -eq 0 ]
    run grep -qF 'if [ "$(ENV_LEAK_GATE)" != "0" ]; then' mk/tests.mk
    [ "$status" -eq 0 ]
}

@test "the nightly runs it on the unsharded log" {
    run grep -A4 'name: Environment leak gate' .github/workflows/nightly.yml
    [ "$status" -eq 0 ]
    contains 'scripts/check_env_leaks.py' "$output"
    contains 'unsharded.log' "$output"
}
