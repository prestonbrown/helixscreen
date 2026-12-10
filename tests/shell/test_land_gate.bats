#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# make land-gate's wiring (scripts/land-gate.sh). make and test-host-run.sh are
# stubbed: each target exits with a verdict the test chooses and records that it
# ran, so these prove which steps run where and that any red step reds the gate
# and shows in the table, without running a real suite.

load helpers

REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
GATE="$REPO_ROOT/scripts/land-gate.sh"

# What make gate-unit prints between the sweep's output and the slow tier's.
MARK="=== land-gate slow tier ==="

ALL_STEPS="app-build ci-shards slow bats ui plugin python theme-tokens xml-schema lint-xml lvgl-event-codes no-mocks splash-link packaging-link quality"

# Every make here is a stub, and a stub must never reach the real make or the
# jobpool shim: JOBPOOL=0 keeps the shim out of any make that does run, and the
# stubs refuse to nest (FAKE_MAKE_DEPTH), so a stub that re-enters make fails
# loudly instead of forking without bound.
setup() {
    export JOBPOOL=0
    # A `make land-gate STAGES=...` rerun exports STAGES to every step it runs,
    # bats included; left set, it reaches the make fragments these tests drive.
    unset FAKE_MAKE_DEPTH LAND_GATE_ACTIVE STAGES
    export TMPDIR="$BATS_TEST_TMPDIR"
    export CALLS="$BATS_TEST_TMPDIR/calls"
    export LAND_GATE_LOGDIR="$BATS_TEST_TMPDIR/logs"
    export LAND_GATE_HISTORY="$BATS_TEST_TMPDIR/history.tsv"
    # A passing gate run in the real tree must never vouch for its HEAD to the
    # real pre-push hook.
    export HELIX_LAND_GATE_STAMP_DIR="$BATS_TEST_TMPDIR/stamps"
    export HELIX_LAND_GATE_SHARED_STAMP_DIR="$BATS_TEST_TMPDIR/shared-stamps"
    : >"$CALLS"
    # A target exits with $RC_<target, - as _>, default 0; no target is "app".
    mock_command_script fake-make '
[ "${FAKE_MAKE_DEPTH:-0}" -lt 1 ] || { echo "fake-make re-entered" >&2; exit 97; }
export FAKE_MAKE_DEPTH=$((${FAKE_MAKE_DEPTH:-0} + 1))
t=app; vars=""
for a in "$@"; do case "$a" in -*) ;; *=*) vars="$vars $a" ;; *) t=$a ;; esac; done
echo "make $t$vars" >> "$CALLS"
echo "start $t" >> "$CALLS.order"
[ "$t" != unit-sweep ] || [ -z "${UNIT_SWEEP_SECS:-}" ] || sleep "$UNIT_SWEEP_SECS"
trap '\''echo "end $t" >> "$CALLS.order"'\'' EXIT
[ "$t" != quality ] || [ -z "${MAKE_QUALITY_HOOK:-}" ] || eval "$MAKE_QUALITY_HOOK"
eval "hook=\${HOOK_$(echo "$t" | tr - _):-}"
[ -z "$hook" ] || eval "$hook"
echo "output of $t"
eval "rc=\${RC_$(echo "$t" | tr - _):-0}"
exit "$rc"'
    mock_command_script fake-test-host-run '
echo "host-run $*" >> "$CALLS"
echo "host-run gate ${HELIX_TEST_GATE:-unset}" >> "$CALLS.env"
case "$1" in
    sweep) echo "host sweep $*"; exit "${RC_host_ci:-0}" ;;
    # make gate-unit: the sweep output, then the slow tier output after the mark,
    # ending with its verdict line; HOST_GATE_UNIT_DIES ends the job before it.
    gate-unit)
        mark=""
        for a in "$@"; do case "$a" in GATE_UNIT_SLOW_MARK=*) mark=${a#*=} ;; esac; done
        echo "host ci-shards output"
        [ "${RC_host_ci:-0}" = 0 ] || echo "x Shard 3 had test failures"
        [ -z "${HOST_GATE_UNIT_DIES:-}" ] || exit 1
        echo "$mark"
        echo "host slow output"
        echo "$mark exit ${RC_host_slow:-0} in 7s"
        echo "after the job"
        exit "${RC_host_ci:-0}" ;;
    --probe) exit 1 ;;
esac'
    # take exits $CLAIM_TAKE_RC (default 0); every call is recorded.
    mock_command_script fake-claim '
echo "claim $*" >> "$CALLS"
case "$1" in take) exit "${CLAIM_TAKE_RC:-0}" ;; esac'
    # The no-mocks check exits $RC_no_mocks (default 0) and records its arguments.
    mock_command_script fake-no-mocks '
echo "no-mocks $*" >> "$CALLS"
echo "output of no-mocks"
exit "${RC_no_mocks:-0}"'
    export MAKE=fake-make TEST_HOST_RUN=fake-test-host-run HELIX_CLAIM=fake-claim
    export NO_MOCKS_CHECK=fake-no-mocks LAND_GATE_BASE_REF=HEAD
    export SPLASH_LINK_BIN_DIR="$BATS_TEST_TMPDIR/splash-bin"
    mkdir -p "$SPLASH_LINK_BIN_DIR"
    touch "$SPLASH_LINK_BIN_DIR/helix-splash" "$SPLASH_LINK_BIN_DIR/helix-watchdog"
    chmod +x "$SPLASH_LINK_BIN_DIR"/helix-*
    export HELIX_TEST_HOST=testhost.invalid HELIX_BUILD_HOSTS_FILE=/nonexistent
    unset CI_SHARDS CI_SHARD_TIMEOUT
    export TEST_HOST=0
    # These tests drive the gate's wiring with every step running; the plan's
    # narrowing has its own tests in test_land_gate_select.bats.
    export HELIX_GATE_FULL=1
    unset LAND_GATE_CHANGED_FILE
}

# No test here runs make in the real tree: a recipe is checked by copying its
# fragment of mk/tests.mk into a scratch Makefile (run_mk_fragment, helpers.bash).
run_fragment() { # <first-line-regex> <target> [make args...]
    run_mk_fragment "$REPO_ROOT/mk/tests.mk" "$@"
}

row() { # <status> <step>: the table row for step has that status
    printf '%s\n' "$output" | grep -Eq "^  $1 +$2 "
}

@test "all green: every step runs, every row passes, and the gate passes" {
    run "$GATE"
    [ "$status" -eq 0 ]
    for s in $ALL_STEPS; do row PASS "$s"; done
    contains "LAND GATE: PASS" "$output"
    grep -qx "make app" "$CALLS"
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=without BATS_ALL=1" "$CALLS"
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=needs BATS_ALL=1" "$CALLS"
    grep -qx "make test-ui-ci" "$CALLS"
    grep -qx "make test-plugin" "$CALLS"
    grep -qx "make test-python" "$CALLS"
    grep -qx "make check-theme-tokens" "$CALLS"
    grep -qx "make check-xml-schema" "$CALLS"
    grep -qx "make lint-xml" "$CALLS"
    grep -qx "make check-lvgl-event-codes" "$CALLS"
    grep -qx "make quality" "$CALLS"
    grep -qx "no-mocks --base $(git rev-parse HEAD)" "$CALLS"
    # CI's esp32-build job is the ESP32 check; the gate compiles no firmware.
    refute_grep "^esp32 " "$CALLS"
    ! printf '%s\n' "$output" | grep -Eq "^  [A-Z]+ +esp32 "
}

@test "the no-mocks check measures from the merge-base; with none its row fails" {
    LAND_GATE_BASE_REF=refs/heads/no-such-branch-for-the-gate run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL no-mocks
    contains "no merge-base between HEAD and refs/heads/no-such-branch-for-the-gate" "$output"
    refute_grep "^no-mocks " "$CALLS"
}

@test "the C++ suite runs once, in CI's 8-shard layout, and CI_SHARDS changes it" {
    run "$GATE"
    [ "$status" -eq 0 ]
    [ "$(grep -c "unit-sweep" "$CALLS")" -eq 1 ]
    grep -qx "make unit-sweep NPROCS=16 SHARD_TIMEOUT=600 SHARD_CRASH_FAILS=1" "$CALLS"
    : >"$CALLS"
    CI_SHARDS=12 run "$GATE"
    grep -qx "make unit-sweep NPROCS=12 SHARD_TIMEOUT=600 SHARD_CRASH_FAILS=1" "$CALLS"
}

@test "a CI-layout shard gets CI's step budget, not the sweep's 300s, and CI_SHARD_TIMEOUT changes it" {
    [ "$(sed -n '/name: Run unit tests/,/run:/s/.*timeout-minutes: *//p' "$REPO_ROOT/.github/workflows/build.yml")" = 10 ]
    TEST_HOST=1 run "$GATE"
    grep -qx "host-run gate-unit GATE_CI_NPROCS=16 GATE_CI_SHARD_TIMEOUT=600 GATE_CI_SELECT= GATE_SLOW_SELECT= GATE_UNIT_SLOW_MARK=$MARK" "$CALLS"
    : >"$CALLS"
    CI_SHARD_TIMEOUT=900 run "$GATE"
    grep -qx "make unit-sweep NPROCS=16 SHARD_TIMEOUT=900 SHARD_CRASH_FAILS=1" "$CALLS"
    refute_grep "make unit-sweep SHARD_TIMEOUT" "$CALLS"
}

@test "each failing step fails the gate and shows FAIL in its own row" {
    local target step
    for pair in app:app-build unit-sweep:ci-shards test-slow:slow test-shell:bats test-ui-ci:ui test-plugin:plugin test-python:python \
                check-theme-tokens:theme-tokens check-xml-schema:xml-schema lint-xml:lint-xml \
                check-lvgl-event-codes:lvgl-event-codes no-mocks:no-mocks; do
        target=${pair%%:*} step=${pair#*:}
        eval "export RC_$(echo "$target" | tr - _)=3"
        run "$GATE"
        eval "unset RC_$(echo "$target" | tr - _)"
        [ "$status" -eq 1 ] || { echo "red $target did not fail the gate"; return 1; }
        row FAIL "$step" || { echo "no FAIL row for $step"; return 1; }
        contains "LAND GATE: FAIL" "$output"
        contains "output of $target" "$output"
    done
}

@test "here the slow tier runs after the CI-layout run" {
    run "$GATE"
    [ "$status" -eq 0 ]
    [ "$(order_of "end unit-sweep")" -lt "$(order_of "start test-slow")" ]
    [ "$(order_of "end test-slow")" -lt "$(order_of "start quality")" ]
}

@test "on the test host the slow tier shares the CI-layout run's job, and keeps its own row and log" {
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    [ "$(grep -c "^host-run " "$CALLS")" -eq 1 ]
    grep -qx "host-run gate-unit GATE_CI_NPROCS=16 GATE_CI_SHARD_TIMEOUT=600 GATE_CI_SELECT= GATE_SLOW_SELECT= GATE_UNIT_SLOW_MARK=$MARK" "$CALLS"
    refute_grep "^make test-slow" "$CALLS"
    refute_grep "^host-run exec" "$CALLS"
    row PASS ci-shards
    row PASS slow
    printf '%s\n' "$output" | grep -Eq "^  PASS +slow +7s"
    [ "$(cat "$LAND_GATE_LOGDIR/slow.log")" = "host slow output" ]
    grep -qx "host ci-shards output" "$LAND_GATE_LOGDIR/ci-shards.log"
}

@test "a red CI-layout run on the test host fails the gate" {
    TEST_HOST=1 RC_host_ci=1 run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL ci-shards
    row PASS slow
}

@test "every test-host run the gate makes is marked as a gate's, so other runs there step down" {
    unset HELIX_TEST_GATE
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    [ -s "$CALLS.env" ]
    [ "$(grep -cvx "host-run gate 1" "$CALLS.env")" -eq 0 ]
}

@test "a red CI-layout run's log ends with the shard failure, not the slow tier's output" {
    TEST_HOST=1 RC_host_ci=1 run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL ci-shards
    grep -qx "x Shard 3 had test failures" "$LAND_GATE_LOGDIR/ci-shards.log"
    refute_grep "host slow output" "$LAND_GATE_LOGDIR/ci-shards.log"
    refute_grep "$MARK" "$LAND_GATE_LOGDIR/ci-shards.log"
    [ "$(cat "$LAND_GATE_LOGDIR/slow.log")" = "host slow output" ]
    contains "x Shard 3 had test failures" "$output"
    lacks "host slow output" "$output"
}

@test "a red slow tier on the test host fails its own row and the gate, not ci-shards" {
    TEST_HOST=1 RC_host_slow=3 run "$GATE"
    [ "$status" -eq 1 ]
    row PASS ci-shards
    row FAIL slow
    contains "LAND GATE: FAIL" "$output"
}

@test "a test-host job that ends before the slow tier reports fails the slow row" {
    TEST_HOST=1 HOST_GATE_UNIT_DIES=1 run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL ci-shards
    row FAIL slow
    grep -Eq "^\[[0-9]{2}:[0-9]{2}:[0-9]{2}\] no result: the test-host job ended before the slow tier reported" "$LAND_GATE_LOGDIR/slow.log"
}

@test "the gate and make gate-unit print the same slow-tier mark" {
    local gate mk
    gate=$(sed -n 's/^GATE_UNIT_SLOW_MARK="\(.*\)"$/\1/p' "$GATE")
    mk=$(sed -n 's/^GATE_UNIT_SLOW_MARK := //p' "$REPO_ROOT/mk/tests.mk")
    [ -n "$gate" ] && [ "$gate" = "$mk" ]
}

# make gate-unit, with the build and the two sub-makes stubbed: the sub-make
# records its arguments, and test-slow waits for unit-sweep to start, so the
# recipe passes only when the two run side by side.
gate_unit_fragment() {
    local dir="$BATS_TEST_TMPDIR/gu"
    mkdir -p "$dir"
    {
        printf 'BUILD_DIR := build\nTEST_BIN := build/bin/helix-tests\n'
        printf 'timeout_run = timeout -k 1 $(1)\n'
        mk_fragment "$REPO_ROOT/mk/tests.mk" '^GATE_UNIT_DIR =' gate-unit
        printf '\ntest-build:\n\t@echo "build" >> "$(CALLS)"\n'
    } >"$dir/Makefile"
    mock_command_script fake-sub-make '
t=""; for a in "$@"; do case "$a" in -*|*=*) ;; *) t=$a ;; esac; done
echo "sub $*" >> "$CALLS"
case "$t" in
    unit-sweep) touch "$CALLS.sweep-started"; echo "sweep output"; sleep 1; exit "${RC_sweep:-0}" ;;
    test-slow)
        for _ in $(seq 50); do [ -e "$CALLS.sweep-started" ] && break; sleep 0.1; done
        [ -e "$CALLS.sweep-started" ] || { echo "slow ran alone"; exit 9; }
        echo "slow output"; sleep "${SLOW_SECS:-0}"; exit "${RC_slow:-0}" ;;
esac'
    (cd "$dir" && make --no-print-directory -f Makefile gate-unit MAKE=fake-sub-make CALLS="$CALLS" "$@")
}

@test "make gate-unit builds once, then runs the CI layout and the slow tier side by side over that binary" {
    run gate_unit_fragment GATE_CI_NPROCS=8 GATE_CI_SHARD_TIMEOUT=600 GATE_CI_SELECT=a.cpp,b.h GATE_SLOW_SELECT=
    [ "$status" -eq 0 ]
    [ "$(grep -cx build "$CALLS")" -eq 1 ]
    grep -qx "sub --no-print-directory -o build/bin/helix-tests SKIP_COMPILE_COMMANDS=1 SHARD_CRASH_FAILS=1 unit-sweep NPROCS=8 SHARD_TIMEOUT=600 TEST_SELECT_CHANGED=a.cpp,b.h" "$CALLS"
    grep -qx "sub --no-print-directory -o build/bin/helix-tests SKIP_COMPILE_COMMANDS=1 SHARD_CRASH_FAILS=1 test-slow TEST_SELECT_CHANGED=" "$CALLS"
    [ "$(printf '%s\n' "$output" | head -n 1)" = "sweep output" ]
    contains "=== land-gate slow tier ===
slow output
=== land-gate slow tier === exit 0 in " "$output"
}

@test "make gate-unit bounds the slow tier: a hang reports exit 124 for the slow row, and the sweep still passes" {
    SLOW_SECS=30 run gate_unit_fragment GATE_SLOW_TIMEOUT=1
    [ "$status" -eq 0 ]
    contains "killed after 1s (GATE_SLOW_TIMEOUT)" "$output"
    printf '%s\n' "$output" | tail -n 1 | grep -Eq "^=== land-gate slow tier === exit 124 in [0-9]+s$"
}

@test "a slow tier that timed out in the test-host job reads TIMEOUT in its own row" {
    TEST_HOST=1 RC_host_slow=124 run "$GATE"
    [ "$status" -eq 1 ]
    row PASS ci-shards
    row TIMEOUT slow
}

# run_serial_slow on its own, with a stand-in binary that hangs.
@test "the [slow][serial] run is bounded by TEST_TIMEOUT and says it was killed" {
    local dir="$BATS_TEST_TMPDIR/serial"
    mkdir -p "$dir"
    printf '#!/bin/sh\nsleep 30\n' >"$dir/hang"
    chmod +x "$dir/hang"
    {
        printf 'TEST_BIN := ./hang\nTEST_TIMEOUT := 1\ntimeout_run = timeout -k 1 $(1)\n'
        sed -n '/^define run_serial_slow/,/^endef/p' "$REPO_ROOT/mk/tests.mk"
        printf 'serial:\n\t@$(call run_serial_slow,"[slow][serial]"); echo "rc=$$?"\n'
    } >"$dir/Makefile"
    run make --no-print-directory -C "$dir" serial
    contains "the [slow][serial] run was killed after 1s" "$output"
    contains "rc=124" "$output"
}

@test "make gate-unit exits with the sweep's status and reports the slow tier's on its last line" {
    RC_slow=4 run gate_unit_fragment
    [ "$status" -eq 0 ]
    printf '%s\n' "$output" | tail -n 1 | grep -Eq "^=== land-gate slow tier === exit 4 in [0-9]+s$"
    : >"$CALLS"; rm -f "$CALLS.sweep-started"
    RC_sweep=3 run gate_unit_fragment
    [ "$status" -ne 0 ]
    # make adds its own error line after the recipe's last one.
    printf '%s\n' "$output" | grep -v '^make: \*\*\*' | tail -n 1 | grep -Eq "^=== land-gate slow tier === exit 0 in [0-9]+s$"
}

@test "a failed app build blocks the UI steps and fails the gate" {
    RC_app=2 run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL app-build
    row BLOCKED ui
    row BLOCKED plugin
    row BLOCKED no-mocks
    row BLOCKED splash-link
    row BLOCKED packaging-link
    row BLOCKED quality
    refute_grep "make test-ui-ci" "$CALLS"
    refute_grep "^no-mocks " "$CALLS"
    row PASS bats
}

@test "packaging-link builds the release configuration in its own build dir; a failed link fails the gate" {
    run "$GATE"
    [ "$status" -eq 0 ]
    row PASS packaging-link
    grep -qx "make app HELIX_PACKAGING=1 BUILD_DIR=build/packaging-link" "$CALLS"

    HOOK_app='case "$*" in *HELIX_PACKAGING=1*) exit 3 ;; esac' run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL packaging-link
    row PASS app-build
}

@test "splash-link builds CI's splash and watchdog targets and needs both binaries" {
    run "$GATE"
    [ "$status" -eq 0 ]
    row PASS splash-link
    grep -qx "make watchdog PLATFORM_TARGET=x86-fbdev SKIP_OPTIONAL_DEPS=1" "$CALLS"
    rm "$SPLASH_LINK_BIN_DIR/helix-watchdog"
    run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL splash-link
    contains "helix-watchdog missing" "$(cat "$LAND_GATE_LOGDIR/splash-link.log")"
    RC_watchdog=2 run "$GATE"
    row FAIL splash-link
}

# order_of <event>: its line number in the stubs' start/end log.
order_of() { grep -nx "$1" "$CALLS.order" | head -n 1 | cut -d: -f1; }

@test "the quality step requires a link boundary verdict" {
    TEST_HOST=1 MAKE_QUALITY_HOOK='echo "link required: ${HELIX_LINK_BOUNDARY_REQUIRED:-no}" >> "$CALLS"' run "$GATE"
    grep -qx "link required: 1" "$CALLS"
}

@test "a local C++ run finishes before quality starts its own makes in the tree" {
    UNIT_SWEEP_SECS=2 run "$GATE"
    [ "$status" -eq 0 ]
    row PASS quality
    [ "$(grep -c "^make quality" "$CALLS")" -eq 1 ]
    [ "$(order_of "end unit-sweep")" -lt "$(order_of "start quality")" ]
}

@test "splash-link starts after quality ends, wherever quality runs" {
    UNIT_SWEEP_SECS=2 run "$GATE"
    [ "$status" -eq 0 ]
    row PASS splash-link
    [ "$(order_of "end quality")" -lt "$(order_of "start watchdog")" ]
    : >"$CALLS.order"
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    [ "$(order_of "end quality")" -lt "$(order_of "start watchdog")" ]
}

@test "splash-link does not wait for a unit lane that died without a quality row" {
    HOOK_unit_sweep="$(kill_lane_hook unit)" run "$GATE"
    [ "$status" -eq 1 ]
    row PASS splash-link
}

@test "bats still runs when the app build fails" {
    RC_app=2 run "$GATE"
    [ "$status" -eq 1 ]
    row PASS bats
}

@test "a local C++ run after a failed app build still blocks quality" {
    RC_app=2 run "$GATE"
    [ "$status" -eq 1 ]
    row PASS ci-shards
    row BLOCKED quality
    refute_grep "make quality" "$CALLS"
}

@test "a test-host C++ run leaves quality in the app lane, beside it" {
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    row PASS quality
    [ "$(grep -c "^make quality" "$CALLS")" -eq 1 ]
}

@test "TEST_HOST=1 exports a load ceiling of zero, so the C++ run does not wait" {
    unset HELIX_TEST_MAX_LOAD
    TEST_HOST=1 MAKE_QUALITY_HOOK='echo "max-load ${HELIX_TEST_MAX_LOAD-unset}" >> "$CALLS"' run "$GATE"
    grep -qx "max-load 0" "$CALLS"
}

@test "TEST_HOST=1 sends the C++ run to the test host, once, and runs none here" {
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    [ "$(grep -c "^host-run gate-unit" "$CALLS")" -eq 1 ]
    grep -qx "host-run gate-unit GATE_CI_NPROCS=16 GATE_CI_SHARD_TIMEOUT=600 GATE_CI_SELECT= GATE_SLOW_SELECT= GATE_UNIT_SLOW_MARK=$MARK" "$CALLS"
    refute_grep "make unit-sweep" "$CALLS"
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=without BATS_ALL=1" "$CALLS"
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=needs BATS_ALL=1" "$CALLS"
    grep -qx "make test-ui-ci" "$CALLS"
}

@test "a test-host C++ run starts only after patches/ is applied here; a failed apply runs no lane" {
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    local applied swept
    applied=$(grep -nx "make apply-patches" "$CALLS" | head -n 1 | cut -d: -f1)
    swept=$(grep -n "^host-run gate-unit" "$CALLS" | head -n 1 | cut -d: -f1)
    [ -n "$applied" ] && [ -n "$swept" ] && [ "$applied" -lt "$swept" ]
    [ "$(order_of "end apply-patches")" -lt "$(order_of "start app")" ]
    : >"$CALLS"
    TEST_HOST=1 RC_apply_patches=2 run "$GATE"
    [ "$status" -eq 1 ]
    contains "output of apply-patches" "$output"
    refute_grep "^host-run gate-unit" "$CALLS"
    refute_grep "^make app$" "$CALLS"
}

@test "a bad TEST_HOST refuses before running anything" {
    TEST_HOST=maybe run "$GATE"
    [ "$status" -eq 2 ]
    [ ! -s "$CALLS" ]
}

# The recipe names $(MAKE), so make runs it even under -n: the script it calls
# is a stub in the scratch directory, never the real gate.
@test "make land-gate hands off to scripts/land-gate.sh with CI_SHARDS" {
    mkdir -p "$BATS_TEST_TMPDIR/mkfrag/scripts"
    printf '#!/bin/sh\necho "stub gate CI_SHARDS=$CI_SHARDS TEST_HOST=$TEST_HOST"\n' \
        >"$BATS_TEST_TMPDIR/mkfrag/scripts/land-gate.sh"
    chmod +x "$BATS_TEST_TMPDIR/mkfrag/scripts/land-gate.sh"
    run run_fragment '^CI_SHARDS [?]=' land-gate land-gate
    [ "$status" -eq 0 ]
    contains "stub gate CI_SHARDS=16 TEST_HOST=" "$output"
    run run_fragment '^CI_SHARDS [?]=' land-gate land-gate CI_SHARDS=12 TEST_HOST=1
    contains "stub gate CI_SHARDS=12 TEST_HOST=1" "$output"
}

# The gate is only worth its name while it runs what CI runs.
@test "test-ui-ci runs build.yml's exact tests/ui pytest invocation, headless" {
    local ci args
    ci=$(grep -E '^\s*run: pytest tests/ui/' "$REPO_ROOT/.github/workflows/build.yml" | sed 's/^ *run: pytest //')
    [ -n "$ci" ]
    args=$(sed -n 's/^UI_CI_PYTEST_ARGS := //p' "$REPO_ROOT/mk/tests.mk")
    [ "$args" = "$ci" ] || { printf 'CI:   %s\nmake: %s\n' "$ci" "$args"; return 1; }
    run run_fragment '^UI_CI_PYTEST_ARGS :=' test-ui-ci -n test-ui-ci
    [ "$status" -eq 0 ]
    contains "pytest $ci;" "$output"
    contains "HELIX_HEADLESS=1 SDL_VIDEODRIVER=dummy" "$output"
}

# A fake helix-tests for the CI-parity case, in python: it lists 32 cases,
# three of them named in the real weights file, each in a file of its own (so
# the plan names every case on its own line), and logs the spec it was asked to
# list to $FAKE_LOG. Listed with an --input-file it lists the names the file
# quotes; run with one, it copies the file to $FAKE_RUNS/<file name>.
parity_fake() { # <path>
    local names="$BATS_TEST_TMPDIR/fake-names"
    awk -F'\t' 'NR > 3 && $2 !~ /[&<>"\\]/ { print $2; if (++n == 3) exit }' \
        "$REPO_ROOT/tests/shard_weights.tsv" >"$names"
    for i in $(seq 1 29); do echo "cheap case $i" >>"$names"; done
    export FAKE_NAMES="$names"
    cat >"$1" <<'PY'
#!/usr/bin/env python3
import os, re, shutil, sys
args = sys.argv[1:]
src = args[args.index("--input-file") + 1] if "--input-file" in args else None
if "--list-tests" in args:
    if src:
        names = [re.sub(r"\\(.)", r"\1", l.strip()[1:-1]) for l in open(src) if l.strip()]
    else:
        with open(os.environ["FAKE_LOG"], "a") as log:
            log.write("list " + " ".join(args[: args.index("--list-tests")]) + "\n")
        names = open(os.environ["FAKE_NAMES"]).read().splitlines()
    print("<MatchingTests>" + "".join(
        f"<TestCase><Name>{n}</Name><SourceInfo><File>tests/unit/f{i}.cpp</File></SourceInfo></TestCase>"
        for i, n in enumerate(names)) + "</MatchingTests>")
    sys.exit(0)
shutil.copy(src, os.path.join(os.environ["FAKE_RUNS"], os.path.basename(src)))
k = sum(1 for l in open(src) if l.strip())
print(f"All tests passed ({k} assertions in {k} test cases)")
PY
    chmod +x "$1"
}

# build.yml's "Run unit tests" step, its ${{ matrix.leg }} set to $1.
ci_unit_step() { # <leg>
    awk '/- name: Run unit tests/ { step = 1; next }
         step && /^ *- name:/ { exit }
         step && /run: \|/ { body = 1; next }
         body { print }' "$REPO_ROOT/.github/workflows/build.yml" |
        sed "s/\${{ matrix.leg }}/$1/g"
}

# The gate is worth its name only while a case shares a process with the same
# neighbours as in CI: CI's unit legs and the gate's ci-shards sweep (unit-sweep
# at CI_SHARDS shards) must list the same selection and run the same plan files.
@test "CI's unit legs run the shard plan the gate's ci-shards sweep runs" {
    local fake="$BATS_TEST_TMPDIR/fake-tests" ci="$BATS_TEST_TMPDIR/ci" shards leg
    export FAKE_LOG FAKE_RUNS
    parity_fake "$fake"

    mkdir -p "$ci/build/bin" "$ci/tests" "$BATS_TEST_TMPDIR/ci-runs"
    cp "$fake" "$ci/build/bin/helix-tests"
    ln -s "$REPO_ROOT/scripts" "$ci/scripts"
    cp "$REPO_ROOT/tests/shard_weights.tsv" "$ci/tests/"
    FAKE_LOG="$BATS_TEST_TMPDIR/ci-list.log" FAKE_RUNS="$BATS_TEST_TMPDIR/ci-runs"
    legs=$(sed -n 's/^ *leg: \[\(.*\)\]$/\1/p' "$REPO_ROOT/.github/workflows/build.yml" | tr -d ,)
    [ -n "$legs" ]
    for leg in $legs; do
        ci_unit_step "$leg" >"$BATS_TEST_TMPDIR/ci-step-$leg.sh"
        run bash -e -c "cd '$ci' && . '$BATS_TEST_TMPDIR/ci-step-$leg.sh'"
        [ "$status" -eq 0 ] || fail "CI leg $leg: $output"
    done

    # The gate's ci-shards step: unit-sweep at make's CI_SHARDS shards.
    unset MAKE
    shards=$(scratch_make -s --eval 'parity-ci-shards: ; @echo $(CI_SHARDS)' parity-ci-shards)
    [ -n "$shards" ]
    # land-gate.sh run by hand takes the same count.
    grep -qxF "CI_SHARDS=\${CI_SHARDS:-$shards}" "$REPO_ROOT/scripts/land-gate.sh"
    mkdir -p "$BATS_TEST_TMPDIR/gate-runs"
    FAKE_LOG="$BATS_TEST_TMPDIR/gate-list.log" FAKE_RUNS="$BATS_TEST_TMPDIR/gate-runs"
    run scratch_make -o test-build unit-sweep TEST_BIN="$fake" NPROCS="$shards" \
        SHARD_ARTIFACT_ROOT="$BATS_TEST_TMPDIR" ENV_LEAK_GATE=0
    [ "$status" -eq 0 ] || fail "gate sweep: $output"

    diff <(sort -u "$BATS_TEST_TMPDIR/ci-list.log") <(sort -u "$BATS_TEST_TMPDIR/gate-list.log") ||
        fail "CI and the gate list different selections"
    [ "$(ls "$BATS_TEST_TMPDIR/gate-runs" | wc -l)" -eq "$shards" ]
    diff -r "$BATS_TEST_TMPDIR/ci-runs" "$BATS_TEST_TMPDIR/gate-runs" ||
        fail "CI and the gate ran different shard plans"
}

@test "a step past LAND_GATE_STEP_TIMEOUT is killed and reads TIMEOUT, failing the gate" {
    mock_command_script fake-make '
[ "${FAKE_MAKE_DEPTH:-0}" -lt 1 ] || { echo "fake-make re-entered" >&2; exit 97; }
export FAKE_MAKE_DEPTH=$((${FAKE_MAKE_DEPTH:-0} + 1))
t=app; for a in "$@"; do case "$a" in -*|*=*) ;; *) t=$a ;; esac; done
echo "make $t" >> "$CALLS"
[ "$t" = lint-xml ] && sleep 30
exit 0'
    LAND_GATE_STEP_TIMEOUT=1 run "$GATE"
    [ "$status" -eq 1 ]
    row TIMEOUT lint-xml
    row PASS bats
}

@test "the gate holds build:<tree> for the run and releases it; a held tree refuses" {
    run "$GATE"
    [ "$status" -eq 0 ]
    grep -q "^claim take build:" "$CALLS"
    grep -q "^claim release-if-owned-by .* build:" "$CALLS"
    : >"$CALLS"
    CLAIM_TAKE_RC=1 run "$GATE"
    [ "$status" -eq 2 ]
    contains "is held" "$output"
    refute_grep "^make" "$CALLS"
}

@test "a tree claimed by the session running the gate is taken as that session" {
    # take succeeds only for the pid named in $CLAIM_OWNER, as helix-claim
    # exempts the holder of the sibling worktree: claim.
    mock_command_script fake-claim '
echo "claim $*" >> "$CALLS"
case "$1" in take) [ "$5" = "$CLAIM_OWNER" ] ;; esac'
    CLAIM_OWNER=$$ run "$GATE"
    [ "$status" -eq 0 ]
    grep -q "^claim take build:.* --pid $$\$" "$CALLS"
    grep -q "^claim release-if-owned-by $$ build:" "$CALLS"
}

@test "the verdict names the commit, marked +dirty when the tree has uncommitted changes" {
    local T="$BATS_TEST_TMPDIR/tree"
    git init -q "$T"
    echo a >"$T/f"; git -C "$T" add f
    git -C "$T" -c user.email=t@t -c user.name=t commit -q -m init
    local sha; sha=$(git -C "$T" rev-parse --short HEAD)
    run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    contains "Land gate on $sha," "$output"
    lacks "+dirty" "$output"
    echo b >"$T/f"
    run bash -c "cd '$T' && '$GATE'"
    contains "Land gate on $sha+dirty" "$output"
    contains "LAND GATE: PASS ($sha+dirty)" "$output"
}

# A one-commit repo the gate runs in, so its HEAD and cleanliness are the test's.
stamp_tree() {
    T="$BATS_TEST_TMPDIR/tree"
    git init -q "$T"
    echo a >"$T/f"; git -C "$T" add f
    git -C "$T" -c user.email=t@t -c user.name=t commit -q -m init
    SHA=$(git -C "$T" rev-parse HEAD)
}

@test "a clean PASS records the full HEAD SHA for pre-push" {
    stamp_tree
    run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    [ -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    [ "$(ls "$HELIX_LAND_GATE_STAMP_DIR")" = "$SHA" ]
    contains "recorded: pushing ${SHA:0:7}" "$output"
}

@test "a failed step or a dirty tree records nothing" {
    stamp_tree
    RC_quality=1 run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 1 ]
    row FAIL quality
    RC_lint_xml=1 run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 1 ]
    echo b >"$T/f"
    run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    contains "+dirty" "$output"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    lacks "recorded:" "$output"
}

@test "an untracked file git does not ignore records nothing; an ignored one does not count" {
    stamp_tree
    echo build/ >"$T/.gitignore"
    git -C "$T" add .gitignore
    git -C "$T" -c user.email=t@t -c user.name=t commit -q -m ignore
    SHA=$(git -C "$T" rev-parse HEAD)
    mkdir "$T/build"; echo o >"$T/build/x.o"
    echo new >"$T/new.cpp"
    run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    contains "+dirty" "$output"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    rm "$T/new.cpp"
    run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    lacks "+dirty" "$output"
    [ -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a gate whose tree is edited during the run records nothing" {
    stamp_tree
    MAKE_QUALITY_HOOK="echo edited >f" run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    lacks "+dirty" "$output"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a tree dirty at the start records nothing, even if clean at the end" {
    stamp_tree
    echo b >"$T/f"
    MAKE_QUALITY_HOOK="echo a >f" run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    contains "+dirty" "$output"
    [ -z "$(git -C "$T" status --porcelain --untracked-files=no)" ]
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a gate whose HEAD moves during the run records nothing" {
    stamp_tree
    # The quality step commits, as a peer committing in the tree mid-gate would.
    RC_quality=0 MAKE_QUALITY_HOOK="git -c user.email=t@t -c user.name=t commit -q --allow-empty -m moved" \
        run bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    [ "$(git -C "$T" rev-parse HEAD)" != "$SHA" ]
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$(git -C "$T" rev-parse HEAD)" ]
}

gate_in_tree() { run bash -c 'cd "$1" && shift && "$@"' _ "$T" "$GATE" "$@"; }

@test "a red step completed by a passing rerun of it on the same commit stamps the commit" {
    stamp_tree
    RC_lint_xml=1 gate_in_tree
    [ "$status" -eq 1 ]
    row FAIL lint-xml
    contains "make land-gate STAGES=lint-xml" "$output"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    : >"$CALLS"
    gate_in_tree --rerun lint-xml
    [ "$status" -eq 0 ]
    for s in $ALL_STEPS; do row PASS "$s"; done
    contains "LAND GATE: PASS (${SHA:0:7}" "$output"
    [ -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    [ -f "$HELIX_LAND_GATE_SHARED_STAMP_DIR/$SHA" ]
    # Only the named step ran: lint-xml tests nothing app-build links.
    [ "$(grep '^make' "$CALLS")" = "make lint-xml" ]
}

@test "on macOS a rerun runs unless it names the C++ suite" {
    stamp_tree
    RC_lint_xml=1 gate_in_tree
    [ "$status" -eq 1 ]
    : >"$CALLS"
    mock_command_script uname 'echo Darwin'
    gate_in_tree --rerun ci-shards
    [ "$status" -eq 2 ]
    contains "land-gate does not run the C++ suite on macOS" "$output"
    [ ! -s "$CALLS" ]
    gate_in_tree --rerun lint-xml
    [ "$status" -eq 0 ]
    [ "$(grep '^make' "$CALLS")" = "make lint-xml" ]
}

@test "a rerun of a step that tests the app build rebuilds the app and reruns every such step" {
    stamp_tree
    RC_test_ui_ci=1 gate_in_tree
    [ "$status" -eq 1 ]
    : >"$CALLS"
    gate_in_tree --rerun ui
    [ "$status" -eq 0 ]
    [ "$(grep '^make' "$CALLS")" = "$(printf 'make app\nmake test-shell BATS_REQUIRED=1 BATS_APP=without BATS_ALL=1\nmake test-shell BATS_REQUIRED=1 BATS_APP=needs BATS_ALL=1\nmake test-ui-ci\nmake quality')" ]
    [ -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a rerun whose app build fails records its dependents BLOCKED and stamps nothing" {
    stamp_tree
    RC_test_ui_ci=1 gate_in_tree
    [ "$status" -eq 1 ]
    : >"$CALLS"
    RC_app=2 gate_in_tree --rerun ui
    [ "$status" -eq 1 ]
    row FAIL app-build
    row BLOCKED ui
    row BLOCKED bats
    row BLOCKED quality
    refute_grep "make test-ui-ci" "$CALLS"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a rerun of the app build reruns its dependents, so a PASS from a failed build never counts" {
    stamp_tree
    # bats runs after a failed build, against whatever binary is on disk.
    RC_app=2 gate_in_tree
    [ "$status" -eq 1 ]
    row PASS bats
    : >"$CALLS"
    RC_test_shell=1 gate_in_tree --rerun app-build,plugin,no-mocks,splash-link,packaging-link
    [ "$status" -eq 1 ]
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=without BATS_ALL=1" "$CALLS"
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=needs BATS_ALL=1" "$CALLS"
    row PASS app-build
    row FAIL bats
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    gate_in_tree --rerun app-build,plugin,no-mocks,splash-link,packaging-link
    [ "$status" -eq 0 ]
    [ -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a rerun whose tree changes while it runs merges nothing" {
    stamp_tree
    RC_lint_xml=1 gate_in_tree
    [ "$status" -eq 1 ]
    HOOK_lint_xml="echo edited >f" gate_in_tree --rerun lint-xml
    [ "$status" -eq 1 ]
    contains "nothing was merged" "$output"
    grep -q "^FAIL " "$LAND_GATE_LOGDIR/results/$SHA/lint-xml"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a red full run of a stamped commit removes its stamp, here and in the shared record" {
    stamp_tree
    gate_in_tree
    [ "$status" -eq 0 ]
    [ -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    [ -f "$HELIX_LAND_GATE_SHARED_STAMP_DIR/$SHA" ]
    RC_lint_xml=1 gate_in_tree
    [ "$status" -eq 1 ]
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    [ ! -e "$HELIX_LAND_GATE_SHARED_STAMP_DIR/$SHA" ]
}

# kill_lane_hook <lane>: shell that, run from inside a step, kill the lane running it, as a crash
# would; the lane then never writes the rows of its remaining steps.
kill_lane_hook() {
    printf '%s' 'p=$PPID; while [ "${p:-1}" -gt 1 ]; do case "$(ps -o args= -p "$p")" in *"--lane '"$1"'"*) kill -9 "$p"; break ;; esac; p=$(ps -o ppid= -p "$p" | tr -d " "); done'
}

@test "a gate told to stop exits only once its lanes have" {
    # The python step takes two seconds to stop after TERM, as a build does.
    HOOK_test_python="trap 'sleep 2; touch \"$BATS_TEST_TMPDIR/lane-stopped\"; exit 1' TERM; sleep 30 & wait" \
        "$GATE" >/dev/null 2>&1 &
    local g=$!
    local i=0
    while ! grep -q "^start test-python" "$CALLS.order" 2>/dev/null && [ "$i" -lt 100 ]; do
        sleep 0.1
        i=$((i + 1))
    done
    sleep 0.3
    kill -TERM "$g"
    wait "$g" || true
    [ -e "$BATS_TEST_TMPDIR/lane-stopped" ]
}

@test "a second run of a commit whose lane dies leaves no earlier PASS standing" {
    stamp_tree
    gate_in_tree
    [ "$status" -eq 0 ]
    HOOK_lint_xml="$(kill_lane_hook fresh)" gate_in_tree
    [ "$status" -eq 1 ]
    contains "no result: its lane died" "$output"
    [ ! -e "$LAND_GATE_LOGDIR/results/$SHA/lint-xml" ]
    gate_in_tree --rerun python
    [ "$status" -eq 1 ]
    row FAIL lint-xml
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a rerun on another commit or a dirty tree is refused and writes nothing" {
    stamp_tree
    RC_test_ui_ci=1 gate_in_tree
    [ "$status" -eq 1 ]
    echo b >"$T/f"
    : >"$CALLS"
    gate_in_tree --rerun ui
    [ "$status" -eq 2 ]
    contains "needs a clean tree" "$output"
    git -C "$T" -c user.email=t@t -c user.name=t commit -qam moved
    gate_in_tree --rerun ui
    [ "$status" -eq 2 ]
    contains "no gate results for HEAD $(git -C "$T" rev-parse --short HEAD)" "$output"
    refute_grep "^make" "$CALLS"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$(git -C "$T" rev-parse HEAD)" ]
}

@test "a gate on a tree dirty at the start records no results, even if clean at the end" {
    stamp_tree
    echo b >"$T/f"
    MAKE_QUALITY_HOOK="echo a >f" RC_test_ui_ci=1 gate_in_tree
    [ "$status" -eq 1 ]
    lacks "STAGES=" "$output"
    [ -z "$(git -C "$T" status --porcelain)" ]
    gate_in_tree --rerun ui
    [ "$status" -eq 2 ]
    contains "no gate results for HEAD" "$output"
}

@test "a rerun whose step still fails, or that leaves another step red, writes nothing" {
    stamp_tree
    RC_test_ui_ci=1 RC_lint_xml=1 gate_in_tree
    [ "$status" -eq 1 ]
    RC_test_ui_ci=1 gate_in_tree --rerun ui
    [ "$status" -eq 1 ]
    row FAIL ui
    contains "LAND GATE: FAIL" "$output"
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    gate_in_tree --rerun ui
    [ "$status" -eq 1 ]
    row PASS ui
    row FAIL lint-xml
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
    gate_in_tree --rerun lint-xml
    [ "$status" -eq 0 ]
    [ -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "a rerun of a step the gate does not have is refused before anything runs" {
    stamp_tree
    gate_in_tree
    [ "$status" -eq 0 ]
    rm -f "$HELIX_LAND_GATE_STAMP_DIR/$SHA"
    : >"$CALLS"
    gate_in_tree --rerun ui,nope
    [ "$status" -eq 2 ]
    contains "land-gate has no step 'nope'" "$output"
    gate_in_tree --rerun ""
    [ "$status" -eq 2 ]
    contains "--rerun needs step names" "$output"
    [ ! -s "$CALLS" ]
    [ ! -e "$HELIX_LAND_GATE_STAMP_DIR/$SHA" ]
}

@test "make land-gate STAGES= hands the steps to the script as --rerun" {
    mkdir -p "$BATS_TEST_TMPDIR/mkfrag/scripts"
    printf '#!/bin/sh\necho "stub gate args=[$*]"\n' >"$BATS_TEST_TMPDIR/mkfrag/scripts/land-gate.sh"
    chmod +x "$BATS_TEST_TMPDIR/mkfrag/scripts/land-gate.sh"
    run run_fragment '^CI_SHARDS [?]=' land-gate land-gate
    [ "$status" -eq 0 ]
    contains "stub gate args=[]" "$output"
    run run_fragment '^CI_SHARDS [?]=' land-gate land-gate STAGES=ui,bats
    contains "stub gate args=[--rerun ui,bats]" "$output"
}

@test "test-shell with BATS_REQUIRED=1 fails when bats is missing; without it, skips" {
    run run_fragment '^BATS_BIN [?]=' test-shell test-shell BATS_BIN=no-such-bats BATS_REQUIRED=1
    [ "$status" -ne 0 ]
    contains "BATS_REQUIRED=1" "$output"
    run run_fragment '^BATS_BIN [?]=' test-shell test-shell BATS_BIN=no-such-bats
    [ "$status" -eq 0 ]
    contains "skipping shell tests" "$output"
}

# A scratch selector stands in for scripts/bats_select.py in the fragment's dir:
# it records its arguments and selects $FAKE_SELECTED.
fake_selector_fragment() {
    mkdir -p "$BATS_TEST_TMPDIR/mkfrag/scripts"
    cat >"$BATS_TEST_TMPDIR/mkfrag/scripts/bats_select.py" <<'PY'
import os, sys
open(os.environ["CALLS"], "a").write(" ".join(["select"] + sys.argv[1:]) + "\n")
print(os.environ.get("FAKE_SELECTED", ""))
PY
    mock_command_script fake-bats 'echo "bats $*" >> "$CALLS"'
}

@test "test-shell hands BATS_APP to the selector as --app, and an empty half runs no bats" {
    unset BATS_ALL BATS_BASE
    fake_selector_fragment
    FAKE_SELECTED="" run run_fragment '^BATS_BIN [?]=' test-shell test-shell \
        BATS_BIN=fake-bats BATS_APP=needs
    grep -qx "select --app needs" "$CALLS"
    : >"$CALLS"
    FAKE_SELECTED="" run run_fragment '^BATS_BIN [?]=' test-shell test-shell BATS_BIN=fake-bats BATS_APP=
    grep -qx "select" "$CALLS"
    : >"$CALLS"
    FAKE_SELECTED="" run run_fragment '^BATS_BIN [?]=' test-shell test-shell \
        BATS_BIN=fake-bats BATS_ALLOW_SERIAL=1 BATS_APP=without
    [ "$status" -eq 0 ]
    grep -qx "select --app without" "$CALLS"
    refute_grep "^bats" "$CALLS"
    contains "no shell test file selected" "$output"
}

# A stubbed step that re-enters the gate (a make target running land-gate, or a
# stub calling make again) must end in a FAIL row, never in unbounded recursion.
@test "stubbed lanes cannot recurse: a nested gate refuses and a re-entering stub stops" {
    mock_command_script fake-make '
[ "${FAKE_MAKE_DEPTH:-0}" -lt 1 ] || { echo "fake-make re-entered" >&2; exit 97; }
export FAKE_MAKE_DEPTH=$((${FAKE_MAKE_DEPTH:-0} + 1))
t=app; for a in "$@"; do case "$a" in -*|*=*) ;; *) t=$a ;; esac; done
echo "make $t" >> "$CALLS"
case "$t" in
    test-shell) "$NESTED_GATE"; exit $? ;;
    lint-xml) fake-make --no-print-directory again; exit $? ;;
esac
exit 0'
    NESTED_GATE="$GATE" run /usr/bin/timeout 120 "$GATE"
    [ "$status" -eq 1 ]
    row FAIL bats
    row FAIL lint-xml
    grep -q "land-gate is already running" "$LAND_GATE_LOGDIR/bats.log"
    grep -q "fake-make re-entered" "$LAND_GATE_LOGDIR/lint-xml.log"
    [ "$(grep -c '^make' "$CALLS")" -lt 20 ]
}

# A gate launched detached (`( make land-gate ) &` from a shell that exits) is
# reparented to init, so the session holding worktree:<tree> is no ancestor of
# it; only the session id it inherited ties it to that claim. The holder here is
# no ancestor of the gate either, so only the id can match it.
detached_gate_fixture() {
    T="$BATS_TEST_TMPDIR/tree"
    git init -q "$T"
    echo a >"$T/f"; git -C "$T" add f
    git -C "$T" -c user.email=t@t -c user.name=t commit -q -m init
    export HELIX_CLAIM="$REPO_ROOT/scripts/helix-claim" HELIX_CLAIM_DIR="$BATS_TEST_TMPDIR/claims"
    # The session's own claim: taken with --session by a stand-in `claude`
    # process that outlives the take.
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    ln -sf "$(command -v bash)" "$BATS_TEST_TMPDIR/fakebin/claude"
    (cd "$T" && exec env HELIX_SESSION_ID=sess-a "$BATS_TEST_TMPDIR/fakebin/claude" -c \
        '"$1" take worktree:tree "session edit" --session >/dev/null || exit 1; exec sleep 120' \
        _ "$HELIX_CLAIM") &
    HOLDER=$!
    local i
    for i in $(seq 100); do
        (cd "$T" && "$HELIX_CLAIM" check worktree:tree >/dev/null 2>&1) || return 0
        sleep 0.05
    done
    return 1
}

teardown() {
    [ -n "${HOLDER:-}" ] && kill "$HOLDER" 2>/dev/null
    return 0
}

@test "a detached gate runs under its own session's worktree: claim" {
    detached_gate_fixture
    run env HELIX_SESSION_ID=sess-a bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 0 ]
    contains "LAND GATE: PASS" "$output"
}

@test "a detached gate outside any session is refused, and says why" {
    detached_gate_fixture
    run env -u HELIX_SESSION_ID -u CLAUDE_CODE_SESSION_ID bash -c "cd '$T' && '$GATE'"
    [ "$status" -eq 2 ]
    contains "is held by another session" "$output"
    contains "outside a session" "$output"
    refute_grep "^make" "$CALLS"
}

@test "with no history the gate says it has no measured time, and records one" {
    run "$GATE"
    [ "$status" -eq 0 ]
    contains "no measured land-gate time yet for full gates with local sweeps" "$output"
    read -r _ secs verdict where _ <"$LAND_GATE_HISTORY"
    [[ "$secs" =~ ^[0-9]+$ ]] || fail "seconds not recorded: $secs"
    [ "$verdict" = PASS ]
    [ "$where" = local ]
}

@test "the ETA is the median and longest of past gates that swept in the same place" {
    printf '%s\n' "1 600 PASS local" "2 1200 FAIL local" "3 900 PASS local" \
        "4 5000 PASS remote" >"$LAND_GATE_HISTORY"
    run "$GATE"
    [ "$status" -eq 0 ]
    contains "expect ~15m (median of the last 3), up to 20m" "$output"
}

@test "a failing gate is recorded as FAIL" {
    RC_lint_xml=1 run "$GATE"
    [ "$status" -ne 0 ]
    [ "$(awk '{print $3}' "$LAND_GATE_HISTORY")" = FAIL ]
}

@test "on macOS a local C++ run refuses in one line naming the test host" {
    mock_command_script uname 'echo Darwin'
    run "$GATE"
    [ "$status" -eq 2 ]
    [ "${#lines[@]}" -eq 1 ]
    contains "TEST_HOST=1 make land-gate sends it to testhost.invalid" "$output"
    [ ! -s "$CALLS" ]
}

@test "on macOS with no test host configured the refusal says how to name one" {
    mock_command_script uname 'echo Darwin'
    HELIX_TEST_HOST= run "$GATE"
    [ "$status" -eq 2 ]
    contains "set HELIX_TEST_HOST in ~/.config/helixscreen/build-hosts.env" "$output"
}

@test "on macOS a C++ run already routed to the test host runs the gate" {
    mock_command_script uname 'echo Darwin'
    TEST_HOST=1 run "$GATE"
    [ "$status" -eq 0 ]
    grep -qx "host-run gate-unit GATE_CI_NPROCS=16 GATE_CI_SHARD_TIMEOUT=600 GATE_CI_SELECT= GATE_SLOW_SELECT= GATE_UNIT_SLOW_MARK=$MARK" "$CALLS"
}

@test "bats starts beside the app build; only the half that drives the binary waits for it" {
    HOOK_app='sleep 2' HOOK_test_shell='echo "shell$vars" >> "$CALLS.order"' run "$GATE"
    [ "$status" -eq 0 ]
    row PASS bats
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=without BATS_ALL=1" "$CALLS"
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=needs BATS_ALL=1" "$CALLS"
    [ "$(order_of "shell BATS_REQUIRED=1 BATS_APP=without BATS_ALL=1")" -lt "$(order_of "end app")" ]
    [ "$(order_of "end app")" -lt "$(order_of "shell BATS_REQUIRED=1 BATS_APP=needs BATS_ALL=1")" ]
}

@test "a bats half past the step timeout reads TIMEOUT" {
    LAND_GATE_STEP_TIMEOUT=2 HOOK_test_shell='case "$vars" in *needs*) sleep 30 ;; esac' run "$GATE"
    [ "$status" -eq 1 ]
    row TIMEOUT bats
    # The half is stopped at its own budget, not at the backstop around both.
    grep -Eq '^TIMEOUT [2-4] ' "$LAND_GATE_LOGDIR/rows/bats"
    # Its log names the half's budget, which is the one that fired.
    grep -qx "killed after 2s (LAND_GATE_STEP_TIMEOUT, bats half needs)" "$LAND_GATE_LOGDIR/bats.log"
    refute_grep "killed after 6s" "$LAND_GATE_LOGDIR/bats.log"
}

@test "a red bats half outranks a timed-out one, in either order" {
    LAND_GATE_STEP_TIMEOUT=2 HOOK_test_shell='case "$vars" in *without*) exit 4 ;; *needs*) sleep 30 ;; esac' run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL bats
    LAND_GATE_STEP_TIMEOUT=2 HOOK_test_shell='case "$vars" in *without*) sleep 30 ;; *needs*) exit 4 ;; esac' run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL bats
}

@test "a red half of bats fails its row, and the other half still runs" {
    HOOK_test_shell='case "$vars" in *without*) exit 4 ;; esac' run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL bats
    grep -qx "make test-shell BATS_REQUIRED=1 BATS_APP=needs BATS_ALL=1" "$CALLS"
}

@test "patches/ is applied before any lane starts, so bats and the freshness checks read patched submodules" {
    run "$GATE"
    [ "$status" -eq 0 ]
    [ "$(order_of "end apply-patches")" -lt "$(order_of "start app")" ]
    [ "$(order_of "end apply-patches")" -lt "$(order_of "start test-shell")" ]
    [ "$(order_of "end apply-patches")" -lt "$(order_of "start test-python")" ]
}

@test "after the app build, ui, plugin, no-mocks and a test-host gate's quality run side by side" {
    TEST_HOST=1 HOOK_test_ui_ci='sleep 2' run "$GATE"
    [ "$status" -eq 0 ]
    for s in ui plugin no-mocks quality; do row PASS "$s"; done
    [ "$(order_of "end app")" -lt "$(order_of "start test-ui-ci")" ]
    [ "$(order_of "start test-plugin")" -lt "$(order_of "end test-ui-ci")" ]
    [ "$(order_of "start quality")" -lt "$(order_of "end test-ui-ci")" ]
}

@test "tests/python runs in the gate's python step" {
    run "$GATE"
    [ "$status" -eq 0 ]
    grep -qx "make test-python" "$CALLS"
}

@test "the history row names the judged commit, its base and every step's verdict and time" {
    RC_lint_xml=1 run "$GATE"
    [ "$status" -eq 1 ]
    local line
    line=$(cat "$LAND_GATE_HISTORY")
    [ "$(echo "$line" | awk '{print $5}')" = "$(git rev-parse HEAD)" ] || [ "$(echo "$line" | awk '{print $5}')" = "$(git rev-parse HEAD)+dirty" ]
    [ "$(echo "$line" | awk '{print $6}')" = "$(git rev-parse HEAD)" ]
    contains " lint-xml=FAIL:" "$line"
    contains " app-build=PASS:" "$line"
    [ "$(echo "$line" | grep -o ' [a-z0-9-]*=[A-Z]*:' | wc -l)" -eq 15 ]
}

@test "app-build records what it recompiled, which shared stamps moved, and the ccache delta" {
    local obj="$BATS_TEST_TMPDIR/obj"
    mkdir -p "$obj/ui"
    echo "cc -O2" >"$obj/.build-flags"
    : >"$obj/ui/old.o"
    touch -d '2001-01-01' "$obj/.build-flags" "$obj/ui/old.o"
    export LAND_GATE_OBJ_DIR="$obj" LAND_GATE_BUILD_DIR="$BATS_TEST_TMPDIR/b"
    mkdir -p "$LAND_GATE_BUILD_DIR"
    : >"$LAND_GATE_BUILD_DIR/.patches-applied"
    touch -d '2001-01-01' "$LAND_GATE_BUILD_DIR/.patches-applied"
    echo 10 >"$BATS_TEST_TMPDIR/misses"
    mock_command_script fake-ccache 'printf "cache_miss\t%s\ndirect_cache_hit\t5\ncleanups_performed\t7\n" "$(cat "'"$BATS_TEST_TMPDIR"'/misses")"'
    export LAND_GATE_CCACHE=fake-ccache
    # The gate counts the objects newer than a marker it touches just before the
    # build. File times move a kernel tick at a time (4 ms at 250 Hz), so the
    # new object waits a few: made in the marker's own tick, it is not newer.
    HOOK_app='echo "cc -O3" >"$LAND_GATE_OBJ_DIR/.build-flags"; sleep 0.02; : >"$LAND_GATE_OBJ_DIR/ui/new.o"; echo 13 >"'"$BATS_TEST_TMPDIR"'/misses"' run "$GATE"
    [ "$status" -eq 0 ]
    local why="$LAND_GATE_LOGDIR/app-build.why.log"
    [ -f "$why" ]
    contains "app-build recompiled 1 object(s)" "$output"
    grep -q "ui/new.o" "$why"
    run grep "old.o" "$why"
    [ "$status" -ne 0 ]
    grep -q "moved: $obj/.build-flags" "$why"
    grep -q "^- cc -O2" "$why"
    grep -q "^+ cc -O3" "$why"
    run grep "\.patches-applied" "$why"
    [ "$status" -ne 0 ]
    grep -q "cache_miss +3" "$LAND_GATE_LOGDIR/app-build.why.log"
}
