#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/run_suite_report.sh — the watch around the Catch2 run
# that make test-vacuous and make test-order-dependence both consume.

load helpers

SCRIPT="scripts/run_suite_report.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/suite-report"
    rm -rf "$WORK"; mkdir -p "$WORK"
    REPORT="$WORK/report.xml"
    BIN="$WORK/fake-suite"
    export SUITE_REPORT_STALL_SECS=30
    export SUITE_REPORT_MAX_SECS=60
    export SUITE_REPORT_PROGRESS_SECS=1
}

# stdin = the fake suite's body, with $OUT bound to the --out path it was given.
fake_suite() {
    {
        echo '#!/usr/bin/env bash'
        echo 'OUT=""'
        echo 'while [ $# -gt 0 ]; do case "$1" in --out) OUT="$2"; shift 2;; *) shift;; esac; done'
        cat
    } > "$BIN"
    chmod +x "$BIN"
}

guard() { run timeout -s KILL 60 bash "$SCRIPT" "$BIN" "~[.]" "$REPORT"; }

stall_after_secs() { export SUITE_REPORT_STALL_SECS="$1"; }

@test "a run that stops inside a case is killed and the case is named" {
    stall_after_secs 2
    fake_suite <<'EOF'
printf '<Catch2TestRun name="t">\n<TestCase name="the case that never returns" filename="t.cpp">\n' > "$OUT"
sleep 300
EOF
    guard
    [ "$status" -eq 1 ]
    contains "STALLED" "$output"
    contains "the case that never returns" "$output"
}

@test "a run that keeps writing but never ends is stopped at the wall clock" {
    export SUITE_REPORT_STALL_SECS=60
    export SUITE_REPORT_MAX_SECS=3
    fake_suite <<'EOF'
printf '<Catch2TestRun name="t">\n<TestCase name="grinds forever" filename="t.cpp">\n' > "$OUT"
while true; do printf '<Expression success="true"/>\n' >> "$OUT"; sleep 0.2; done
EOF
    guard
    [ "$status" -eq 1 ]
    contains "TIMED OUT" "$output"
    contains "grinds forever" "$output"
}

@test "a run that produces no report at all fails as unusable" {
    fake_suite <<'EOF'
exit 3
EOF
    guard
    [ "$status" -eq 2 ]
    contains "no report produced" "$output"
}

@test "a failing suite still yields a usable report" {
    fake_suite <<'EOF'
printf '<Catch2TestRun name="t">\n<TestCase name="one" filename="t.cpp"/>\n</Catch2TestRun>\n' > "$OUT"
exit 1
EOF
    guard
    [ "$status" -eq 0 ]
    contains "suite exit 1" "$output"
}

