#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# make full-test-run's split mode (scripts/full-test-run.sh).
#
# With TEST_HOST=1 the unit sweep runs on the test host while bats runs here, and the gate
# passes only when both do. make and test-host-run.sh are stubbed: each reports a
# verdict the test chooses and records that it ran.

GATE="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/full-test-run.sh"

setup() {
    load helpers
    # The make stub never reaches the real make or the jobpool shim, and refuses to nest.
    export JOBPOOL=0
    unset FAKE_MAKE_DEPTH
    export TMPDIR="$BATS_TEST_TMPDIR"
    export CALLS="$BATS_TEST_TMPDIR/calls"
    # <target> exits with $MAKE_<target>_RC (unit_sweep, test_shell), default 0.
    mock_command_script fake-make '
[ "${FAKE_MAKE_DEPTH:-0}" -lt 1 ] || { echo "fake-make re-entered" >&2; exit 97; }
export FAKE_MAKE_DEPTH=$((${FAKE_MAKE_DEPTH:-0} + 1))
for a in "$@"; do case "$a" in -*) ;; *) t=$a ;; esac; done
echo "make $t" >> "$CALLS"
case "$t" in
    unit-sweep) exit "${MAKE_unit_sweep_RC:-0}" ;;
    test-shell) exit "${MAKE_test_shell_RC:-0}" ;;
esac'
    mock_command_script fake-test-host-run '
echo "host-run $*" >> "$CALLS"
case "$1" in
    sweep) echo "test-host sweep output"; exit "${HOST_SWEEP_RC:-0}" ;;
    --probe) exit "${HOST_PROBE_RC:-1}" ;;
esac'
    export MAKE=fake-make TEST_HOST_RUN=fake-test-host-run
    export HELIX_TEST_HOST=testhost.invalid
    unset TEST_HOST HELIX_TEST_HOST_AUTO
}

@test "TEST_HOST=1: the sweep goes to the test host, bats runs here, and both green passes" {
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    grep -qx "host-run sweep" "$CALLS"
    grep -qx "make test-shell" "$CALLS"
    refute_grep "make unit-sweep" "$CALLS"
    contains "test-host unit sweep: passed" "$output"
    contains "local shell suite: passed" "$output"
}

@test "TEST_HOST=1: a red test-host sweep with green bats fails the gate" {
    TEST_HOST=1 HOST_SWEEP_RC=1 run "$GATE"
    [ "$status" -ne 0 ]
    contains "test-host unit sweep: FAILED" "$output"
    contains "local shell suite: passed" "$output"
    contains "test-host sweep output" "$output"
}

@test "TEST_HOST=1: green test-host sweep with red bats fails the gate" {
    TEST_HOST=1 MAKE_test_shell_RC=2 run "$GATE"
    [ "$status" -ne 0 ]
    contains "test-host unit sweep: passed" "$output"
    contains "local shell suite: FAILED" "$output"
}

@test "unset TEST_HOST follows the probe by default" {
    HOST_PROBE_RC=0 run "$GATE"
    [ "$status" -eq 0 ]
    grep -qx "host-run --probe" "$CALLS"
    grep -qx "host-run sweep" "$CALLS"

    : > "$CALLS"
    HOST_PROBE_RC=1 run "$GATE"
    [ "$status" -eq 0 ]
    grep -qx "make unit-sweep" "$CALLS"
    refute_grep "host-run sweep" "$CALLS"
}

# The stand-in test-host-run.sh starts a child in place of its job ssh. A real
# background job ignores the terminal's Ctrl-C and, once setsid has detached
# it, the terminal's hangup too, so only the gate itself is signalled here:
# what stops the test-host run must be the gate's own cleanup.
gate_signal_takes_the_run_down() { # <signal>
    mock_command_script fake-test-host-run '
sleep 60 & echo $! > "$BATS_TEST_TMPDIR/child.pid"
echo $$ > "$BATS_TEST_TMPDIR/host.pid"
wait'
    mock_command_script fake-make 'sleep 2'
    TEST_HOST=1 "$GATE" > "$BATS_TEST_TMPDIR/out" 2>&1 &
    local gate=$!
    for _ in $(seq 1 200); do [ -s "$BATS_TEST_TMPDIR/child.pid" ] && break; sleep 0.05; done
    [ -s "$BATS_TEST_TMPDIR/child.pid" ]
    kill "-$1" "$gate"
    for _ in $(seq 1 200); do kill -0 "$gate" 2>/dev/null || break; sleep 0.05; done
    local z c alive=0
    z=$(cat "$BATS_TEST_TMPDIR/host.pid"); c=$(cat "$BATS_TEST_TMPDIR/child.pid")
    for _ in $(seq 1 100); do kill -0 "$c" 2>/dev/null || break; sleep 0.05; done
    kill -0 "$z" 2>/dev/null && alive=1
    kill -0 "$c" 2>/dev/null && alive=1
    kill "$z" "$c" 2>/dev/null || true
    [ "$alive" -eq 0 ]
}

