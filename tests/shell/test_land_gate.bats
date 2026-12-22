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

@test "a red CI-layout run on the test host fails the gate" {
    TEST_HOST=1 RC_host_ci=1 run "$GATE"
    [ "$status" -eq 1 ]
    row FAIL ci-shards
    row PASS slow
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

