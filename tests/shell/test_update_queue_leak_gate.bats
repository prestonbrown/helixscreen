#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_update_queue_leaks.py — the cross-test UpdateQueue
# leak ratchet (#1166).
#
# The gate's hard problem is that a leak has two names and only one of them is
# stable. The PRODUCER is the queue_update() site that left a callback behind; the
# VICTIM is whichever test ran next and drained it. Keying the baseline on the
# victim was #1170: four identical unsharded runs of one binary moved the victim
# set by 4 tests while the producer tag set did not move at all, so nightly went
# red naming an innocent test.
#
# Keying everything on the producer is not available either — 266 of ~305 reports
# are <untagged>. So the key depends on attribution quality, and these tests pin
# both halves of that bargain: the flap it must now tolerate, and the genuinely new
# leaks it must still catch. The second half is the property most at risk, because
# every step that buys stability here buys it by ignoring something.

load helpers

GATE="scripts/check_update_queue_leaks.py"
BASELINE="scripts/update_queue_leak_baseline.txt"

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

# --- the #1170 flap, which must now be tolerated ---------------------------

# --- genuinely new leaks, which must still fail ----------------------------

@test "a new untagged leaker fails, keyed by the test that leaked it" {
    # The common case: most queue_update() sites pass no tag, so the victim name is
    # the only identity available. If this stopped failing, the change would have
    # blinded the gate to 84% of the population.
    leak "known leaker" 1 "<untagged>"
    leak "brand new test nobody baselined" 1 "<untagged>"
    finish_run
    printf 'max-untagged-callbacks: 2\ntest:known leaker\n' > "$BASE"
    run_gate
    [ "$status" -eq 1 ]
    contains 'test:brand new test nobody baselined' "$output"
    [[ "$output" != *'test:known leaker'* ]]
}

@test "a new tagged producer fails even when its victim is already baselined" {
    # Producer-keyed means a new queue_update() site is caught wherever it lands —
    # including inside a test that is already a known leaker, which a victim-keyed
    # baseline would have waved through.
    leak "known leaker" 1 "<untagged>"
    leak "known leaker" 2 "NewThing::brand_new_site x2"
    finish_run
    printf 'max-untagged-callbacks: 1\ntest:known leaker\n' > "$BASE"
    run_gate
    [ "$status" -eq 1 ]
    [[ "$output" == *'tag:NewThing::brand_new_site'* ]]
}

@test "an extra untagged callback inside a baselined test trips the ceiling" {
    # The key set alone is blind here: the victim is already listed, so no new key
    # appears. This is the whole reason the baseline carries a count as well.
    leak "known leaker" 4 "<untagged> x4"
    finish_run
    printf 'max-untagged-callbacks: 3\ntest:known leaker\n' > "$BASE"
    run_gate
    [ "$status" -eq 1 ]
    contains 'exceeds the baseline ceiling' "$output"
    [[ "$output" == *'4 untagged'* ]]
}

# --- the companion SITES line must stay invisible to the gate --------------

# --- the log must be a real, complete run ----------------------------------

@test "a log with no Catch2 summary is rejected rather than read as zero leaks" {
    # The listener reports on stderr and Catch2 summarizes on stdout, so a log
    # missing 2>&1 looks clean. That must not pass.
    printf 'max-untagged-callbacks: 717\ntest:known leaker\n' > "$BASE"
    run_gate
    [ "$status" -eq 2 ]
    [[ "$output" == *'no Catch2 run summary'* ]]
}

# --- baseline file handling ------------------------------------------------

# --- the committed baseline ------------------------------------------------

