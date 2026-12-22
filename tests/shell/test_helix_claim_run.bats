#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `helix-claim run heavy:<what> -- cmd` holds a claim for exactly as long as the
# command runs, owned by the wrapper, and passes the command's status through.
# `resources` is a read-only snapshot that must never hang on an unreachable test host.

load helpers

CLAIM="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/helix-claim"

setup() {
    export HELIX_CLAIM_DIR="$BATS_TEST_TMPDIR/claims"
    mkdir -p "$HELIX_CLAIM_DIR"
    CF="$HELIX_CLAIM_DIR/heavy_t.json"
}

teardown() {
    for f in child gc; do
        [ -s "$BATS_TEST_TMPDIR/$f" ] && kill -KILL "$(cat "$BATS_TEST_TMPDIR/$f")" 2>/dev/null
    done
    for p in ${OWNER:-} ${WRAP:-}; do kill "$p" 2>/dev/null; done
    return 0
}

wait_for_file() {
    for _ in $(seq 50); do [ -s "$1" ] && return 0; sleep 0.1; done
    return 1
}

@test "run passes a non-zero exit through and still releases" {
    run "$CLAIM" run heavy:t --note n -- sh -c 'exit 7'
    [ "$status" -eq 7 ]
    [ ! -e "$CF" ]
}

@test "SIGTERM to the wrapper kills the command's grandchildren too" {
    "$CLAIM" run heavy:t -- sh -c "sleep 300 & echo \$! > '$BATS_TEST_TMPDIR/gc'; wait" &
    WRAP=$!
    wait_for_file "$BATS_TEST_TMPDIR/gc"
    kill -TERM "$WRAP"
    local rc=0; wait "$WRAP" || rc=$?
    [ "$rc" -eq 143 ]
    sleep 0.2
    refute kill -0 "$(cat "$BATS_TEST_TMPDIR/gc")" 2>/dev/null
    [ ! -e "$CF" ]
}

@test "the claim stays LIVE while the command outlives a SIGKILLed wrapper" {
    "$CLAIM" run heavy:t -- sh -c "echo \$\$ > '$BATS_TEST_TMPDIR/child'; exec sleep 60" &
    WRAP=$!
    wait_for_file "$BATS_TEST_TMPDIR/child"
    kill -KILL "$WRAP"
    wait "$WRAP" || true
    run "$CLAIM" check heavy:t
    [ "$status" -eq 1 ]
    contains "LIVE" "$output"
    kill -KILL "$(cat "$BATS_TEST_TMPDIR/child")"
    sleep 0.2
    run "$CLAIM" check heavy:t
    [ "$status" -eq 0 ]
}

@test "a refused take leaves the command unrun" {
    sleep 120 &
    OWNER=$!
    "$CLAIM" take heavy:t "someone else" --pid "$OWNER" >/dev/null
    run "$CLAIM" run heavy:t -- touch "$BATS_TEST_TMPDIR/ran"
    [ "$status" -eq 75 ]
    contains "REFUSED" "$output"
    [ ! -e "$BATS_TEST_TMPDIR/ran" ]
    contains "someone else" "$(cat "$CF")"
}

