#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The unit sweep's shard runner (`run_tests_parallel` in mk/tests.mk). With a
# jobpool live it launches shards in batches of three, each batch under one
# `jobpool with-token` held for the batch's whole life, so every sweep on the
# box together runs at most three shards per pool token. Without a pool it
# runs each shard on its own. A shard that exits on a signal after its
# assertions passed warns, unless SHARD_CRASH_FAILS=1 (land-gate) fails it.
# A shard's budget is its timeout stretched by the load other work puts on the
# host (scripts/shard_budget.sh, at most twice), which the sweep's first line
# and each shard header say; the triage's budgets stretch with it.
#
# The test binary and the pool are fakes: the binary prints which token it ran
# under and fails, hangs or crashes on request, and the pool logs every token
# it hands out and takes back.

bats_require_minimum_version 1.5.0
load helpers

setup() {
    unset JOBPOOL
    # Every sweep here runs as an idle host unless a case names a load: the real
    # one-minute average would stretch the short budgets these cases time out on.
    export HELIX_SHARD_HOST_LOAD=0 HELIX_SHARD_HOST_CORES=72
    export HELIX_JOBPOOL="$BATS_TEST_TMPDIR/fake-jobpool"
    export POOL_LOG="$BATS_TEST_TMPDIR/pool.log"
    FAKE_BIN="$BATS_TEST_TMPDIR/fake-tests"
    cat > "$FAKE_BIN" <<'EOF'
#!/bin/sh
i=""
while [ $# -gt 0 ]; do
    [ "$1" = --shard-index ] && i=$2
    shift
done
echo "ran under token=${FAKE_TOKEN:-none}"
[ "$i" = "${FAIL_SHARD:-x}" ] && { echo "test cases: 1 | 1 failed"; exit 1; }
[ -n "${HELIX_TEST_PROGRESS_FILE:-}" ] && echo "running case of shard $i" > "$HELIX_TEST_PROGRESS_FILE"
[ "$i" = "${HANG_SHARD:-x}" ] && sleep "${HANG_SECS:-5}"
[ "$i" = "${LEAK_SHARD:-x}" ] && echo '[ISOLATION-LEAK] test "leaky case" did not restore: HOME (auto-healed)'
echo "All tests passed"
[ "$i" = "${CRASH_SHARD:-x}" ] && exit 139
[ -n "${FAKE_TOKEN:-}" ] && echo "end $FAKE_TOKEN" >> "$POOL_LOG"
exit 0
EOF
    chmod +x "$FAKE_BIN"
}

# A case that leaves the environment changed fails the sweep whatever the
# shards' exit statuses say, and ENV_LEAK_GATE=0 skips that check.
@test "a case that leaves an environment variable changed fails the sweep" {
    JOBPOOL=0 LEAK_SHARD=1 run sweep 4
    [ "$status" -ne 0 ]
    contains "leaky case left changed: HOME" "$output"
    contains "A test case left the process changed for later cases" "$output"
    contains "One or more test shards failed" "$output"
    JOBPOOL=0 LEAK_SHARD=1 ENV_LEAK_GATE=0 run sweep 4
    [ "$status" -eq 0 ]
    lacks "left changed" "$output"
    lacks "One or more test shards failed" "$output"
    JOBPOOL=0 run sweep 4
    [ "$status" -eq 0 ]
    contains "no case left an environment variable or the working directory changed" "$output"
}

# A live pool. with-token logs take/give around the command and names the
# token in FAKE_TOKEN so the shards can report which one they ran under.
live_pool() {
    cat > "$HELIX_JOBPOOL" <<'EOF'
#!/bin/sh
case "$1" in
    target) echo 4 ;;
    with-token)
        shift; [ "$1" = -- ] && shift
        n=$(date +%s%N)
        echo "take $n" >> "$POOL_LOG"
        FAKE_TOKEN=$n "$@"; rc=$?
        echo "give $n" >> "$POOL_LOG"
        exit $rc ;;
    *) exit 2 ;;
esac
EOF
    chmod +x "$HELIX_JOBPOOL"
}

# sweep SHARDS [make overrides...]: run the shard runner alone, no build,
# split by position (this fake binary cannot list its cases).
sweep() {
    local n=$1; shift
    scratch_make TEST_BIN="$FAKE_BIN" NPROCS="$n" SHARD_PLAN=0 \
        SHARD_ARTIFACT_ROOT="$BATS_TEST_TMPDIR" SHARD_RETRIES=1 "$@" \
        --eval 'sweep-under-test: ; @$(call run_tests_parallel,"~[.]")' sweep-under-test
}

# A fake binary with six cases, each in a file of its own. Listed with an
# --input-file it lists the names the file's lines quote (LOSE_CASE is never
# listed); run with one it logs "<shard file> <line>" for each to RAN_LOG and
# reports their count, one fewer from SHORT_SHARD's file. CRASH_SHARD's file
# dies by SIGSEGV before its totals, or after them with CRASH_AFTER_TOTALS=1.
plan_fake() {
    FAKE_BIN="$BATS_TEST_TMPDIR/fake-plan-tests"
    export RAN_LOG="$BATS_TEST_TMPDIR/ran.log"
    cat > "$FAKE_BIN" <<'EOF'
#!/bin/bash
input="" listing=0
while [ $# -gt 0 ]; do
    case "$1" in
        --input-file) input=$2; shift ;;
        --list-tests) listing=1 ;;
        --shard-index) echo "split by position"; echo "All tests passed (1 assertion in 1 test case)"; exit 0 ;;
    esac
    shift
done
if [ "$listing" = 1 ]; then
    if [ -n "$input" ]; then
        mapfile -t names < <(sed -e 's/^"\(.*\)"$/\1/' -e 's/\\\(.\)/\1/g' "$input")
    else
        names=(heavy-a heavy-b "#7 cheap, one" cheap-2 cheap-3 cheap-4)
    fi
    echo '<?xml version="1.0"?><MatchingTests>'
    i=0
    for n in "${names[@]}"; do
        i=$((i + 1))
        [ -n "$input" ] && [ "$n" = "${LOSE_CASE:-}" ] && continue
        echo "<TestCase><Name>$n</Name><SourceInfo><File>tests/unit/f$i.cpp</File></SourceInfo></TestCase>"
    done
    echo '</MatchingTests>'
    exit 0
fi
sed "s|^|${input##*/} |" "$input" >> "$RAN_LOG"
k=$(wc -l < "$input" | tr -d ' ')
case "$input" in */"${SHORT_SHARD:-x}".txt) k=$((k - 1)) ;; esac
crash=0
case "$input" in */"${CRASH_SHARD:-x}".txt) crash=1 ;; esac
[ "$crash" = 1 ] && [ -z "${CRASH_AFTER_TOTALS:-}" ] && kill -SEGV $$
echo "All tests passed (1 assertion in $k test cases)"
[ "$crash" = 1 ] && kill -SEGV $$
exit 0
EOF
    chmod +x "$FAKE_BIN"
    WEIGHTS="$BATS_TEST_TMPDIR/weights.tsv"
    printf '# default 0.01\n5.0\theavy-a\n5.0\theavy-b\n' > "$WEIGHTS"
}

# planned_sweep SHARDS [make overrides...]: the runner as unit-sweep calls it.
planned_sweep() {
    local n=$1; shift
    scratch_make TEST_BIN="$FAKE_BIN" NPROCS="$n" SHARD_WEIGHTS="$WEIGHTS" SHARD_PLAN_MAX=64 \
        SHARD_ARTIFACT_ROOT="$BATS_TEST_TMPDIR" SHARD_RETRIES=1 "$@" \
        --eval 'sweep-under-test: ; @$(call run_tests_parallel,"~[.]")' sweep-under-test
}

# More shards than cores queue for the CPU, so balancing them buys nothing for
# the plan's cost: only a sweep of at most SHARD_PLAN_MAX shards is planned.
@test "a sweep is planned at up to SHARD_PLAN_MAX shards and split by position past it" {
    plan_fake
    JOBPOOL=0 run planned_sweep 3 SHARD_PLAN_MAX=3
    [ "$status" -eq 0 ] || fail "$output"
    contains "shard plan: 6 cases in 3 shards" "$output"
    lacks "split by position" "$output"
    JOBPOOL=0 run planned_sweep 3 SHARD_PLAN_MAX=2
    [ "$status" -eq 0 ] || fail "$output"
    lacks "shard plan:" "$output"
    contains "split=position" "$output"
}

# land-gate's CI_SHARDS sweep must match CI's composition on a host of any
# size, so the default threshold never falls below it.
@test "on a host with fewer cores than CI_SHARDS, a sweep of CI_SHARDS shards is still planned" {
    plan_fake
    mock_command_script nproc 'echo 2'
    local args=(TEST_BIN="$FAKE_BIN" SHARD_WEIGHTS="$WEIGHTS" CI_SHARDS=3
        SHARD_ARTIFACT_ROOT="$BATS_TEST_TMPDIR" SHARD_RETRIES=1
        --eval 'sweep-under-test: ; @$(call run_tests_parallel,"~[.]")' sweep-under-test)
    JOBPOOL=0 run scratch_make NPROCS=3 "${args[@]}"
    [ "$status" -eq 0 ] || fail "$output"
    contains "shard plan: 6 cases in 3 shards" "$output"
    JOBPOOL=0 run scratch_make NPROCS=4 "${args[@]}"
    [ "$status" -eq 0 ] || fail "$output"
    lacks "shard plan:" "$output"
}

@test "a declaration-order sweep runs each shard from its measured plan, every case once" {
    plan_fake
    JOBPOOL=0 run planned_sweep 2
    [ "$status" -eq 0 ]
    contains "shard plan: 6 cases in 2 shards, 2 by measured time" "$output"
    contains "split=measured" "$output"
    lacks "split by position" "$output"
    [ "$(cut -d' ' -f2- "$RAN_LOG" | sort)" = "$(printf '%s\n' '"#7 cheap\, one"' '"cheap-2"' '"cheap-3"' '"cheap-4"' '"heavy-a"' '"heavy-b"')" ]
    # The two measured cases hold nearly all the time, so they run apart.
    [ "$(grep heavy-a "$RAN_LOG" | cut -d' ' -f1)" != "$(grep heavy-b "$RAN_LOG" | cut -d' ' -f1)" ]
}

@test "a plan whose shards do not list every case once fails the sweep before any shard runs" {
    plan_fake
    JOBPOOL=0 LOSE_CASE=cheap-3 run planned_sweep 2
    [ "$status" -ne 0 ]
    contains "1 case(s) in no shard, e.g. 'cheap-3'" "$output"
    contains "the shard plan failed" "$output"
    [ ! -e "$RAN_LOG" ]
}

@test "a planned sweep whose shards ran fewer cases than the plan holds fails" {
    plan_fake
    JOBPOOL=0 SHORT_SHARD=1 run planned_sweep 2
    [ "$status" -ne 0 ]
    contains "Shard 1 ran 2 of the 3 case(s) its plan holds" "$output"
    lacks "Shard 0 ran" "$output"
}

# A shard that dies between cases prints no totals: the cases still queued in
# it never ran, so the sweep fails even where a crash alone only warns.
@test "a planned shard that dies before its totals fails the sweep; one that dies after them warns" {
    plan_fake
    JOBPOOL=0 CRASH_SHARD=1 run planned_sweep 2 SHARD_CRASH_FAILS=0
    [ "$status" -ne 0 ]
    contains "Shard 1 crashed after its assertions passed (signal 11)" "$output"
    contains "Shard 1 ran 0 of the 3 case(s) its plan holds" "$output"
    contains "One or more test shards failed" "$output"
    JOBPOOL=0 CRASH_SHARD=1 CRASH_AFTER_TOTALS=1 run planned_sweep 2 SHARD_CRASH_FAILS=0
    [ "$status" -eq 0 ] || fail "$output"
    contains "Shard 1 crashed after its assertions passed (signal 11)" "$output"
    lacks "of the 3 case(s) its plan holds" "$output"
}

@test "a sweep with order flags, or SHARD_PLAN=0, splits by position" {
    plan_fake
    JOBPOOL=0 run scratch_make TEST_BIN="$FAKE_BIN" NPROCS=2 SHARD_WEIGHTS="$WEIGHTS" \
        SHARD_ARTIFACT_ROOT="$BATS_TEST_TMPDIR" \
        --eval 'sweep-under-test: ; @$(call run_tests_parallel,"~[.]",2,--order rand)' sweep-under-test
    [ "$status" -eq 0 ]
    contains "split by position" "$output"
    lacks "shard plan:" "$output"
    JOBPOOL=0 run planned_sweep 2 SHARD_PLAN=0
    [ "$status" -eq 0 ]
    contains "split by position" "$output"
    lacks "shard plan:" "$output"
}

@test "a sweep with no weights file says so and splits by position" {
    plan_fake
    JOBPOOL=0 run planned_sweep 2 SHARD_WEIGHTS="$BATS_TEST_TMPDIR/none.tsv"
    [ "$status" -eq 0 ]
    contains "shards split by position" "$output"
    contains "split by position" "$output"
}

token_of() { # <shard> <output>
    printf '%s\n' "$2" | sed -n "s/^\[shard $1\] ran under token=//p"
}

@test "with a pool, shards run three to a token and every token comes back" {
    live_pool
    run sweep 7
    [ "$status" -eq 0 ]
    contains "batches of 3" "$output"
    [ "$(grep -c '^take' "$POOL_LOG")" -eq 3 ]
    [ "$(grep -c '^give' "$POOL_LOG")" -eq 3 ]
    local i
    for i in 0 1 2 3 4 5 6; do [ -n "$(token_of $i "$output")" ]; done
    [ "$(token_of 0 "$output")" = "$(token_of 2 "$output")" ]
    [ "$(token_of 3 "$output")" = "$(token_of 5 "$output")" ]
    [ "$(token_of 2 "$output")" != "$(token_of 3 "$output")" ]
    [ "$(token_of 6 "$output")" != "$(token_of 5 "$output")" ]
    [ "$(token_of 0 "$output")" != none ]
    # A token goes back only after every shard it covers has finished.
    [ "$(grep -c '^end' "$POOL_LOG")" -eq 7 ]
    run awk '$1 == "give" { gone[$2] = 1 } $1 == "end" && gone[$2] { print "late: " $0 }' "$POOL_LOG"
    [ -z "$output" ]
}

@test "a failing and a timed-out shard are reported, and their tokens come back" {
    live_pool
    HANG_SECS=3 FAIL_SHARD=1 HANG_SHARD=4 run sweep 6 SHARD_TIMEOUT=1
    [ "$status" -ne 0 ]
    contains "Shard 1 had test failures" "$output"
    contains "Shard 4 failed (exit 124)" "$output"
    contains "One or more test shards failed" "$output"
    [ "$(grep -c '^take' "$POOL_LOG")" -eq 2 ]
    [ "$(grep -c '^give' "$POOL_LOG")" -eq 2 ]
}

@test "a timed-out shard is named by the case it was running" {
    HANG_SECS=3 HANG_SHARD=2 run sweep 3 SHARD_TIMEOUT=1
    [ "$status" -ne 0 ]
    contains "Shard 2 failed (exit 124)" "$output"
    contains "died inside: case of shard 2" "$output"
    lacks "died inside: case of shard 1" "$output"
}

@test "a shard's budget is the timeout itself on an idle host" {
    HELIX_SHARD_HOST_LOAD=0 HELIX_SHARD_HOST_CORES=72 run scripts/shard_budget.sh 300
    [ "$status" -eq 0 ]
    [ "$output" = "300 100 0 72 0" ]
}

@test "a shard's budget stretches with the load other work puts on the host" {
    HELIX_SHARD_HOST_LOAD=11700 HELIX_SHARD_HOST_CORES=72 run scripts/shard_budget.sh 300
    [ "$output" = "492 164 11700 72 0" ]
    HELIX_SHARD_HOST_LOAD=600 HELIX_SHARD_HOST_CORES=4 run scripts/shard_budget.sh 300
    [ "$output" = "525 175 600 4 0" ]
}

@test "the stretch stops at twice, and a capped budget says so" {
    HELIX_SHARD_HOST_LOAD=700 HELIX_SHARD_HOST_CORES=4 run scripts/shard_budget.sh 300
    [ "$output" = "600 200 700 4 0" ]
    HELIX_SHARD_HOST_LOAD=7100 HELIX_SHARD_HOST_CORES=4 run scripts/shard_budget.sh 300
    [ "$output" = "600 200 7100 4 1" ]
    HELIX_SHARD_HOST_LOAD=40000 HELIX_SHARD_HOST_CORES=72 run scripts/shard_budget.sh 300
    [ "$output" = "600 200 40000 72 1" ]
    SHARD_BUDGET_CAP_X100=150 HELIX_SHARD_HOST_LOAD=11700 HELIX_SHARD_HOST_CORES=72 \
        run scripts/shard_budget.sh 300
    [ "$output" = "450 150 11700 72 1" ]
}

@test "without a named load the host's own one-minute average and core count are read" {
    unset HELIX_SHARD_HOST_LOAD HELIX_SHARD_HOST_CORES
    run scripts/shard_budget.sh 300
    [ "$status" -eq 0 ]
    [ "$(cut -d' ' -f4 <<< "$output")" = "$(nproc)" ]
    [[ "$output" =~ ^[0-9]+\ (1[0-9][0-9]|200)\ [0-9]+\ [1-9][0-9]*\ [01]$ ]]
}

@test "the sweep's first line and each shard header say when the host's load stretches the budget" {
    HELIX_SHARD_HOST_LOAD=0 HELIX_SHARD_HOST_CORES=72 run sweep 3
    [ "$status" -eq 0 ]
    contains "(timeout=300s)..." "$output"
    lacks "stretches" "$output"
    contains "=== shard 0/3 " "$output"
    contains "budget=300s" "$output"

    HELIX_SHARD_HOST_LOAD=11700 HELIX_SHARD_HOST_CORES=72 run sweep 3
    [ "$status" -eq 0 ]
    contains "(timeout=300s: host load 117.00 on 72 cores stretches it to 492s)..." "$output"
    contains "budget=492s" "$output"
    lacks "capped" "$output"

    HELIX_SHARD_HOST_LOAD=40000 HELIX_SHARD_HOST_CORES=72 run sweep 3
    [ "$status" -eq 0 ]
    contains "stretches it to 600s, capped at twice" "$output"
}

@test "a shard that only a loaded host starves gets the stretched budget" {
    HANG_SHARD=2 run sweep 3 SHARD_TIMEOUT=4
    [ "$status" -ne 0 ]
    contains "Shard 2 failed (exit 124)" "$output"

    HELIX_SHARD_HOST_LOAD=11700 HELIX_SHARD_HOST_CORES=72 HANG_SHARD=2 run sweep 3 SHARD_TIMEOUT=4
    [ "$status" -eq 0 ]
    contains "stretches it to 7s" "$output"
}

@test "the triage's budgets stretch with the shard's" {
    HANG_SECS=3 HELIX_SHARD_HOST_LOAD=11700 HELIX_SHARD_HOST_CORES=72 HANG_SHARD=2 run sweep 3 SHARD_TIMEOUT=1
    [ "$status" -ne 0 ]
    contains "Shard 2 failed (exit 124)" "$output"
    contains "triage: up to 2s per re-run, 1800s for every failed shard together" "$output"
    contains "re-run timeout 2s, this shard's triage budget 4s" "$output"
}

@test "a with-token that cannot start still runs its shards" {
    printf '#!/bin/sh\n[ "$1" = target ] && echo 4 && exit 0\nexit 1\n' > "$HELIX_JOBPOOL"
    chmod +x "$HELIX_JOBPOOL"
    run sweep 4
    [ "$status" -eq 0 ]
    local i
    for i in 0 1 2 3; do [ "$(token_of $i "$output")" = none ]; done
}

@test "without a pool every shard runs on its own, untouched" {
    live_pool
    JOBPOOL=0 run sweep 5
    [ "$status" -eq 0 ]
    lacks "batches of" "$output"
    [ ! -e "$POOL_LOG" ]
    local i
    for i in 0 1 2 3 4; do [ "$(token_of $i "$output")" = none ]; done
}

@test "a shard crashing after its assertions passed warns, and fails under SHARD_CRASH_FAILS=1" {
    JOBPOOL=0 CRASH_SHARD=2 run sweep 4
    [ "$status" -eq 0 ]
    contains "Shard 2 crashed after its assertions passed (signal 11)" "$output"
    lacks "One or more test shards failed" "$output"
    JOBPOOL=0 CRASH_SHARD=2 run sweep 4 SHARD_CRASH_FAILS=1
    [ "$status" -ne 0 ]
    contains "Shard 2 crashed after its assertions passed (signal 11)" "$output"
    contains "One or more test shards failed" "$output"
}

# make shard-weights over a fake that writes one 0.3 s case per shard to the
# XML report it is given, and fails FAIL_SHARD.
weights_run() { # [make overrides...]
    WEIGHT_BIN="$BATS_TEST_TMPDIR/fake-weights-tests"
    cat > "$WEIGHT_BIN" <<'PY'
#!/usr/bin/env python3
import os, sys
a = sys.argv[1:]
i = a[a.index("--shard-index") + 1]
out = next(x.split("::out=", 1)[1] for x in a if x.startswith("xml::out="))
open(out, "w").write('<Catch2TestRun><TestCase name="case %s">'
                     '<OverallResult success="true" durationInSeconds="0.3"/></TestCase></Catch2TestRun>' % i)
sys.exit(1 if i == os.environ.get("FAIL_SHARD") else 0)
PY
    chmod +x "$WEIGHT_BIN"
    scratch_make -o test-build shard-weights TEST_BIN="$WEIGHT_BIN" SHARD_WEIGHT_RUNS=2 \
        SHARD_WEIGHT_SHARDS=3 SHARD_WEIGHTS="$BATS_TEST_TMPDIR/w.tsv" "$@"
}

@test "shard-weights runs each process under a pool token and writes nothing when a shard fails" {
    live_pool
    run weights_run
    [ "$status" -eq 0 ] || fail "$output"
    [ "$(grep -c '^take' "$POOL_LOG")" -eq 6 ]
    [ "$(grep -vc '^#' "$BATS_TEST_TMPDIR/w.tsv")" -eq 3 ]
    grep -qx "$(printf '0.300\tcase 2')" "$BATS_TEST_TMPDIR/w.tsv"
    cp "$BATS_TEST_TMPDIR/w.tsv" "$BATS_TEST_TMPDIR/before.tsv"
    FAIL_SHARD=1 run weights_run
    [ "$status" -ne 0 ]
    contains "a shard of run 1 failed" "$output"
    cmp "$BATS_TEST_TMPDIR/w.tsv" "$BATS_TEST_TMPDIR/before.tsv"
}
