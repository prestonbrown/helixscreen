#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_update_queue_leaks.py — the cross-test UpdateQueue
# leak ratchet (#1166).

load helpers

GATE="scripts/check_update_queue_leaks.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/uq_leaks"
    mkdir -p "$FIXTURE_DIR"
    LOG="$FIXTURE_DIR/run.log"
    BASE="$FIXTURE_DIR/baseline.txt"
    : > "$LOG"
}

# Append one [ISOLATION-LEAK] report: leak <test> <count> <producers>
leak() {
    printf '[ISOLATION-LEAK] test "%s" left %s queued UpdateQueue callback(s); discarded. Producers: %s\n' \
        "$1" "$2" "$3" >> "$LOG"
}

# Catch2 writes this to stdout; without it the gate refuses to read silence as
# "zero leaks". Every fixture log needs one.
finish_run() {
    printf 'test cases: 100 | 100 passed\nassertions: 500 | 500 passed\n' >> "$LOG"
}

run_gate() { run python3 "$GATE" --baseline "$BASE" "$LOG"; }

@test "a new leaking test, a new tagged producer or one extra untagged callback fails" {
    local name count producer ceiling want
    while IFS='|' read -r name count producer ceiling want; do
        : > "$LOG"
        leak "known leaker" 1 "<untagged>"
        leak "$name" "$count" "$producer"
        finish_run
        printf 'max-untagged-callbacks: %s\ntest:known leaker\n' "$ceiling" > "$BASE"
        run_gate
        [ "$status" -eq 1 ] && [[ "$output" == *"$want"* ]] || { echo "row: $want: $status $output"; return 1; }
        [[ "$output" != *'test:known leaker'* ]] || { echo "row: $want: names the baselined test"; return 1; }
    done <<'ROWS'
brand new test|1|<untagged>|2|test:brand new test
known leaker|2|NewThing::brand_new_site x2|1|tag:NewThing::brand_new_site
known leaker|3|<untagged> x3|3|exceeds the baseline ceiling
ROWS
}

@test "a log with no Catch2 summary is rejected rather than read as zero leaks" {
    # The listener reports on stderr and Catch2 summarizes on stdout, so a log
    # missing 2>&1 looks clean. That must not pass.
    printf 'max-untagged-callbacks: 717\ntest:known leaker\n' > "$BASE"
    run_gate
    [ "$status" -eq 2 ]
    [[ "$output" == *'no Catch2 run summary'* ]]
}
