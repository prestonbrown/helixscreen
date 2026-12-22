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

@test "TEST_HOST=1: the sweep goes to the test host, bats runs here, and a red half fails the gate" {
    local row sweep_rc shell_rc sweep shell failed
    for row in '0 0 passed passed' '1 0 FAILED passed' '0 2 passed FAILED'; do
        read -r sweep_rc shell_rc sweep shell <<<"$row"
        : >"$CALLS"
        TEST_HOST=1 HOST_SWEEP_RC=$sweep_rc MAKE_test_shell_RC=$shell_rc run "$GATE"
        failed=$((status != 0))
        [ "$failed" -eq $((sweep_rc + shell_rc > 0)) ] &&
            contains "test-host unit sweep: $sweep" "$output" &&
            contains "local shell suite: $shell" "$output" &&
            grep -qx "host-run sweep" "$CALLS" && grep -qx "make test-shell" "$CALLS" &&
            refute_grep "make unit-sweep" "$CALLS" &&
            { [ "$sweep_rc" -eq 0 ] || contains "test-host sweep output" "$output"; } ||
            { echo "row: $row"; echo "$output"; return 1; }
    done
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
