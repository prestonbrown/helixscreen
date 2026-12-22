#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/mutate_diff.py — the gate that reverts each changed
# hunk and looks for red.
#
# This is the only tool in the set that is an oracle rather than a screen, so
# what has to be pinned is the verdict logic and the safety of the tree. The
# fixture stubs `make test-build` and the test binary, which is enough: the
# script's real work is hunk surgery and verdict accounting, not building.
#
# The safety half matters as much as the verdicts. The script writes to the
# working tree, and it restores by writing back saved bytes rather than by
# `git checkout`, precisely so it can never discard unrelated uncommitted work.
# If "the tree is byte-identical afterwards" ever stops holding, the tool is
# dangerous rather than merely wrong.
#
# The stubs below model what a real suite and a real build tell the gate, not
# just whether they succeeded. A stub that means "a test detects this" prints
# what Catch2 prints for a failing assertion, and the stub `make test-build`
# leaves a different binary behind, because those are the two things a `killed`
# verdict rests on: the suite named a failing test, and it was running this
# mutant when it did.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"; mkdir -p "$WORK/scripts" "$WORK/src" "$WORK/build/bin"
    cp "$REPO_ROOT/scripts/mutate_diff.py" "$WORK/scripts/"
    # mutate_diff.py imports its base resolution from beside itself, so a fixture
    # that copies one without the other has no script to run at all.
    cp "$REPO_ROOT/scripts/diff_base.py" "$WORK/scripts/"

    printf 'int f(int n) {\n    return n + 1;\n}\n' > "$WORK/src/feature.cpp"
    git -C "$WORK" init -q
    git -C "$WORK" config user.email t@t
    git -C "$WORK" config user.name t
    git -C "$WORK" add src/feature.cpp scripts/mutate_diff.py
    git -C "$WORK" commit -qm base
    BASE=$(git -C "$WORK" rev-parse HEAD)

    # The change under test.
    printf 'int f(int n) {\n    return n + 2;   // NEW_BEHAVIOR\n}\n' > "$WORK/src/feature.cpp"

    stub_make_relinks

    # A tooling hunk is judged by bats AND pytest, and the script reaches pytest
    # through the repo venv's interpreter. Standing one up here makes pytest a
    # property of the fixture, so a verdict does not depend on what the host
    # happens to have installed globally.
    stub_pytest_installed
}

# What a Catch2 run prints when an assertion fails, as a line of shell for a
# stub suite to run. The gate reads this rather than the exit code: a runner
# that exits non-zero without naming a failing test has judged nothing, so a
# stub that only exits 1 models a crash and not a detection.
catch2_fail_cmd() {
    printf '%s\n' \
        'echo "tests/unit/test_feature.cpp:11: FAILED:"' \
        'echo "  REQUIRE( f(0) == 2 )"' \
        'echo "assertions: 1 | 1 failed"'
}

# `make test-build` as the gate reads it: a build that runs leaves a different
# binary behind. The gate fingerprints the test binary either side of a mutant's
# build, because a build that changes nothing leaves the suite running a binary
# the mutant is not in.
stub_make_relinks() {
    printf 'test-build:\n\t@[ -e build/bin/helix-tests ] && printf "\\n# relinked\\n" >> build/bin/helix-tests || true\n' \
        > "$WORK/Makefile"
}

# The venv interpreter the script runs pytest through, with pytest importable
# and its suite green: `-c` answers the availability probe, `-m` runs the suite.
# Any other invocation is one the fixture does not model, and fails loudly.
stub_pytest_installed() {
    mkdir -p "$WORK/.venv/bin"
    cat > "$WORK/.venv/bin/python3" <<'EOF'
#!/usr/bin/env bash
case "$1" in
    -c|-m) exit 0 ;;
esac
exit 1
EOF
    chmod +x "$WORK/.venv/bin/python3"
}

# The same interpreter with no pytest installed: it runs, and every invocation
# through it fails at the import.
stub_pytest_absent() {
    printf '#!/usr/bin/env bash\nexit 1\n' > "$WORK/.venv/bin/python3"
    chmod +x "$WORK/.venv/bin/python3"
}

# A stub suite that fails when the marker is gone — i.e. a test that DETECTS
# the change. Reverting the hunk must therefore kill the mutant. $1, when given,
# is echoed on every run, so a test can tell one run's log from another's.
stub_tests_that_detect() {
    cat > "$WORK/build/bin/helix-tests" <<EOF
#!/usr/bin/env bash
echo "${1:-catch2 stub}"
grep -q NEW_BEHAVIOR src/feature.cpp && exit 0
$(catch2_fail_cmd)
exit 1
EOF
    chmod +x "$WORK/build/bin/helix-tests"
}

# The venv interpreter with pytest importable, whose suite exits non-zero
# without naming a failing test once the marker is gone — a collection error,
# which judges nothing about the mutant.
stub_pytest_aborts_on_revert() {
    mkdir -p "$WORK/.venv/bin"
    cat > "$WORK/.venv/bin/python3" <<'EOF'
#!/usr/bin/env bash
case "$1" in
    -c) exit 0 ;;
    -m) grep -q new scripts/gate.sh && exit 0
        echo "ERROR tests/python/test_ok.py"
        echo "Interrupted: 1 error during collection"
        exit 2 ;;
esac
exit 1
EOF
    chmod +x "$WORK/.venv/bin/python3"
}

# A stub suite that passes either way — a test that does not detect the change.
stub_tests_that_ignore() {
    printf '#!/usr/bin/env bash\nexit 0\n' > "$WORK/build/bin/helix-tests"
    chmod +x "$WORK/build/bin/helix-tests"
}

mutate() { ( cd "$WORK" && python3 scripts/mutate_diff.py --base "$BASE" --shards 1 "$@" ); }

# No --base: the script has to work out for itself what this branch was cut from.
mutate_auto() { ( cd "$WORK" && python3 scripts/mutate_diff.py --shards 1 "$@" ); }

@test "a hunk a test detects is reported killed" {
    stub_tests_that_detect
    run mutate
    [ "$status" -eq 0 ]
    contains "killed" "$output"
    [[ "$output" != *"SURVIVED"* ]]
}

@test "a hunk no test detects is reported SURVIVED and fails the gate" {
    stub_tests_that_ignore
    run mutate
    [ "$status" -eq 1 ]
    [[ "$output" == *"SURVIVED"* ]]
}

@test "a red baseline is refused instead of reporting every hunk killed" {
    # Without this check a broken suite makes every mutant look detected.
    cat > "$WORK/build/bin/helix-tests" <<EOF
#!/usr/bin/env bash
$(catch2_fail_cmd)
exit 1
EOF
    chmod +x "$WORK/build/bin/helix-tests"
    run mutate
    [ "$status" -eq 2 ]
    [[ "$output" == *"baseline catch2 suite is RED"* ]]
}

@test "a build that fails for the mutant is uncompilable, never a kill" {
    stub_tests_that_detect
    printf 'test-build:\n\t@grep -q NEW_BEHAVIOR src/feature.cpp\n' > "$WORK/Makefile"
    run mutate
    contains "uncompilable" "$output"
    [[ "$output" != *"killed"* ]]
}

@test "the working tree is byte-identical after a run" {
    stub_tests_that_detect
    before=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    run mutate
    after=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    [ "$before" = "$after" ]
}

@test "the tree is restored even when the mutant build fails" {
    stub_tests_that_detect
    printf 'test-build:\n\t@grep -q NEW_BEHAVIOR src/feature.cpp\n' > "$WORK/Makefile"
    before=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    run mutate
    after=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    [ "$before" = "$after" ]
}

@test "a killed run says CLEAN in as many words" {
    stub_tests_that_detect
    run mutate
    [ "$status" -eq 0 ]
    [[ "$output" == *"VERDICT: CLEAN"* ]]
}

# --- the run log ------------------------------------------------------------
#
# The log is opened with 'w' and carries every verdict and every suite's
# stdout. Two trees sharing one path truncate and interleave each other, which
# destroys the per-hunk attribution the gate exists to produce -- so the
# default is named for the worktree, and the path the run reports is the path
# it actually writes.

# The log is also the only record of the output behind a verdict, and a verdict
# gets disputed after the run that produced it has ended. Opened 'w' with
# nothing kept, the next run is the one thing that has to happen for that record
# to be gone -- so the previous run's log is retained, and a listing, which
# judges nothing, does not get to spend that slot.

# --- what a verdict rests on ------------------------------------------------
#
# `killed` is the verdict nobody re-checks: SURVIVED fails the gate and gets
# scrutiny, uncompilable and unreversible are documented as never a kill, but a
# kill is the answer the operator was hoping for and it gets quoted in a commit
# body as proof. So a kill has to be earned twice over -- the suite has to name
# a failing test, and it has to have been running this mutant when it did.
#
# Both halves fail in the same direction and borrow the PREVIOUS hunk's red: a
# process that exits non-zero for its own reasons reads as a detection, and a
# build that changes nothing leaves the previous mutant's binary under the next
# hunk's suite.

@test "a suite that exits non-zero without naming a failing test is not a kill" {
    # Exit 134 after a green summary is a shard aborting during static
    # destruction. By exit code alone that is indistinguishable from a
    # detection, so the verdict comes out of the suite's own output instead.
    cat > "$WORK/build/bin/helix-tests" <<'SUITE'
#!/usr/bin/env bash
grep -q NEW_BEHAVIOR src/feature.cpp && exit 0
echo "All tests passed (2 assertions in 1 test case)"
exit 134
SUITE
    chmod +x "$WORK/build/bin/helix-tests"
    run mutate
    lacks "killed" "$output"
    contains "INCONCLUSIVE" "$output"
    contains "exited 134" "$output"
    [ "$status" -eq 3 ]
}

# --- a suite that hangs ------------------------------------------------------
#
# A mutant can deadlock the suite instead of failing it, and a run that waits
# on it waits forever. The hang is a detection only once confirmed: the first
# timeout re-runs the mutant at twice the limit, and the verdict says which
# kind of kill a second hang confirmed. The whole process group dies with the
# timeout. The stub's child proves the kill reaches the group and not just the
# runner, and its output is redirected off the pipe so the green baseline run
# can return.

@test "a suite that hangs is killed at the timeout, not waited on forever" {
    cat > "$WORK/build/bin/helix-tests" <<'SUITE'
#!/usr/bin/env bash
echo $$ > .suite-pid
grep -q NEW_BEHAVIOR src/feature.cpp && exit 0
sleep 300 >/dev/null 2>&1 &
echo $! > .child-pid
wait
SUITE
    chmod +x "$WORK/build/bin/helix-tests"
    before=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    run mutate --timeout 3
    [ "$status" -eq 0 ]
    contains "killed (timeout)" "$output"
    contains "re-running at 2x" "$output"
    contains "VERDICT: CLEAN (1 by timeout: re-confirmed hang)" "$output"
    after=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    [ "$before" = "$after" ]
    # No orphan: the runner and the child it spawned are both gone.
    for p in $(cat "$WORK/.suite-pid") $(cat "$WORK/.child-pid"); do
        n=0
        while kill -0 "$p" 2>/dev/null && [ "$n" -lt 50 ]; do
            sleep 0.1; n=$((n + 1))
        done
        if kill -0 "$p" 2>/dev/null; then fail "pid $p survived the timeout kill"; fi
    done
}

# The run's own cap, not the suite's timeout: --max-minutes stops a suite that is
# still running, and its runner and the child the runner spawned die with it.
stub_tests_that_outlast_the_cap() {
    cat > "$WORK/build/bin/helix-tests" <<'SUITE'
#!/usr/bin/env bash
grep -q NEW_BEHAVIOR src/feature.cpp && grep -qs NEW_BEHAVIOR src/second.cpp && exit 0
echo $$ >> "$PIDS"
sleep 300 >/dev/null 2>&1 &
echo $! >> "$PIDS"
wait
SUITE
    chmod +x "$WORK/build/bin/helix-tests"
}

assert_all_dead() {
    [ -s "$PIDS" ] || fail "the suite never ran the mutant"
    for p in $(cat "$PIDS"); do
        n=0
        while kill -0 "$p" 2>/dev/null && [ "$n" -lt 50 ]; do
            sleep 0.1; n=$((n + 1))
        done
        if kill -0 "$p" 2>/dev/null; then kill -9 "$p"; fail "pid $p outlived the --max-minutes stop"; fi
    done
}

@test "the time cap stops a running suite in a worker copy too" {
    export PIDS="$BATS_TEST_TMPDIR/suite-pids"
    printf 'int g() { return 1; }\n' > "$WORK/src/second.cpp"
    git -C "$WORK" add src/second.cpp
    git -C "$WORK" commit -qm second -- src/second.cpp
    BASE=$(git -C "$WORK" rev-parse HEAD)
    printf 'int g() { return 2; }  // NEW_BEHAVIOR\n' > "$WORK/src/second.cpp"
    stub_tests_that_outlast_the_cap
    SECONDS=0
    MUTATE_DIFF_PLAIN_COPY=1 run mutate --max-minutes 0.1 --timeout 600 --workers 2
    [ "$SECONDS" -lt 60 ] || fail "the run waited ${SECONDS}s for the suite the cap stopped"
    [ "$status" -eq 3 ] || fail "$output"
    contains "2 workers, each in a copy of the tree" "$output"
    contains "UNEXAMINED    src/feature.cpp:1" "$output"
    contains "UNEXAMINED    src/second.cpp:1" "$output"
    assert_all_dead
}

@test "a red suite after a build that changed nothing is not a kill" {
    # Nothing was relinked, so the suite ran whatever binary the last build left
    # and its red cannot be about this mutant.
    stub_tests_that_detect
    printf 'test-build:\n\t@true\n' > "$WORK/Makefile"
    run mutate
    lacks "killed" "$output"
    contains "INCONCLUSIVE" "$output"
    contains "left the test binary untouched" "$output"
    [ "$status" -eq 3 ]
}

@test "the drifted file is reported, not overwritten" {
    # What is on disk may be a reversion this run failed to undo or an edit
    # another session made to a shared tree, and from inside the run the two are
    # indistinguishable. Writing it back would destroy the second to repair the
    # first.
    printf 'int g(int n) {\n    return n + 9;   // SECOND\n}\n' > "$WORK/src/other.cpp"
    git -C "$WORK" add -N src/other.cpp
    cat > "$WORK/build/bin/helix-tests" <<SUITE
#!/usr/bin/env bash
echo tampered >> src/other.cpp
grep -q NEW_BEHAVIOR src/feature.cpp && exit 0
$(catch2_fail_cmd)
exit 1
SUITE
    chmod +x "$WORK/build/bin/helix-tests"
    run mutate
    [ "$status" -eq 2 ]
    # More lines than the capture holds: the file is as the run left it, not as
    # the run would like it to be.
    [ "$(grep -c tampered "$WORK/src/other.cpp")" -gt 1 ]
}

# --- coverage honesty -------------------------------------------------------
#
# The gate's answer is cited in commit bodies as evidence that a change is
# pinned by tests, so the one thing it must never do is answer "clean" about a
# file it did not open. Anything the mutation operator cannot reach has to
# reach the report under its own name and take the run out of CLEAN, whether it
# was unreachable by path, by a missing runner, or by the operator's own
# --limit. These tests are that property.

@test "a changed file no strategy covers is named and takes the run out of CLEAN" {
    stub_tests_that_detect
    mkdir -p "$WORK/android/app"
    printf 'versionCode 7\n' > "$WORK/android/app/build.gradle"
    git -C "$WORK" add -N android/app/build.gradle
    run mutate
    [ "$status" -eq 3 ]
    contains "NOT COVERED" "$output"
    contains "android/app/build.gradle" "$output"
    contains "VERDICT: INCOMPLETE" "$output"
    [[ "$output" != *"VERDICT: CLEAN"* ]]
}

@test "an uncompilable mutant leaves the run incomplete, never clean" {
    # A compiler error proves the code is load-bearing for the build, not that
    # any test would notice it changing, so the hunk is still unproven.
    stub_tests_that_detect
    printf 'test-build:\n\t@grep -q NEW_BEHAVIOR src/feature.cpp\n' > "$WORK/Makefile"
    run mutate
    [ "$status" -eq 3 ]
    contains "uncompilable" "$output"
    contains "VERDICT: INCOMPLETE" "$output"
    [[ "$output" != *"VERDICT: CLEAN"* ]]
}

# --- widened scope ----------------------------------------------------------

@test "a runtime XML change is mutated without a build" {
    mkdir -p "$WORK/ui_xml"
    printf '<view><lv_label text="old"/></view>\n' > "$WORK/ui_xml/home.xml"
    git -C "$WORK" add src/feature.cpp ui_xml/home.xml
    git -C "$WORK" commit -qm xml
    BASE=$(git -C "$WORK" rev-parse HEAD)
    printf '<view><lv_label text="new"/></view>\n' > "$WORK/ui_xml/home.xml"
    # Reverting the XML must be visible to the suite with no compile, so the
    # stub Makefile fails loudly if the tool reaches for one.
    printf 'test-build:\n\t@true\n' > "$WORK/Makefile"
    cat > "$WORK/build/bin/helix-tests" <<EOF
#!/usr/bin/env bash
grep -q 'text="new"' ui_xml/home.xml && exit 0
$(catch2_fail_cmd)
exit 1
EOF
    chmod +x "$WORK/build/bin/helix-tests"
    run mutate
    [ "$status" -eq 0 ]
    contains "ui_xml/home.xml" "$output"
    contains "[data]" "$output"
    [[ "$output" == *"killed"* ]]
}

# --- the suite binary behind a build-free strategy --------------------------
#
# A `data` hunk is visible with no build -- the binary reads ui_xml/ off the
# source tree -- but the suite that judges it is still a compiled program, so
# every catch2 run has to answer for the binary whether or not this hunk paid
# for a build. The binary can be absent without this run having removed it: a
# peer make in the same tree drops it in prune-orphan-test-objs (whenever a
# test source is gone) or clean-tests, after this run linked it.
#
# The zero-build property is the constraint on the answer. Giving `data` a build
# would make the suite reachable and cost every XML hunk a compile and a
# whole-program link, which is what makes the widened scope affordable, so a
# build here has to be conditional on the binary actually being gone.

# Re-point the fixture at a data-only change: the C++ edit goes into the base, so
# the only hunk left is an XML attribute, whose strategy needs no build.
data_only_change() {
    mkdir -p "$WORK/ui_xml"
    printf '<view><lv_label text="old"/></view>\n' > "$WORK/ui_xml/home.xml"
    git -C "$WORK" add src/feature.cpp ui_xml/home.xml
    git -C "$WORK" commit -qm xml
    BASE=$(git -C "$WORK" rev-parse HEAD)
    printf '<view><lv_label text="new"/></view>\n' > "$WORK/ui_xml/home.xml"
}

# A `make test-build` that links the stub suite from $WORK/.suite and records
# every invocation, so a test can assert how many builds a run cost.
stub_make_links_suite() {
    BUILD_LOG="$(dirname "$WORK")/builds"
    : > "$BUILD_LOG"
    printf 'test-build:\n\t@echo build >> %s\n\t@cp %s/.suite build/bin/helix-tests\n\t@chmod +x build/bin/helix-tests\n' \
        "$BUILD_LOG" "$WORK" > "$WORK/Makefile"
}

# A `make test-build` that exits 0 and leaves no binary — the shape the prune
# race produces, where the link succeeded and something else took the output.
stub_make_leaves_no_binary() {
    BUILD_LOG="$(dirname "$WORK")/builds"
    : > "$BUILD_LOG"
    printf 'test-build:\n\t@echo build >> %s\n' "$BUILD_LOG" > "$WORK/Makefile"
}

builds_run() { awk 'END { print NR }' "$BUILD_LOG"; }

# The stub suite detects the XML change, and a peer make prunes the binary once
# the first suite run is over: the next run finds nothing to exec.
stub_tests_pruned_after_first_run() {
    cat > "$WORK/.suite" <<EOF
#!/usr/bin/env bash
[ -e .pruned ] || { : > .pruned; rm -f build/bin/helix-tests; }
grep -q 'text="new"' ui_xml/home.xml && exit 0
$(catch2_fail_cmd)
exit 1
EOF
    cp "$WORK/.suite" "$WORK/build/bin/helix-tests"
    chmod +x "$WORK/.suite" "$WORK/build/bin/helix-tests"
}

@test "the tree is restored when a suite cannot start mid-run" {
    data_only_change
    stub_make_leaves_no_binary
    stub_tests_pruned_after_first_run
    before=$(sha256sum "$WORK/ui_xml/home.xml" | cut -d' ' -f1)
    run mutate
    after=$(sha256sum "$WORK/ui_xml/home.xml" | cut -d' ' -f1)
    [ "$before" = "$after" ]
}

@test "a shell script is mutated against the bats suite" {
    mkdir -p "$WORK/tests/shell" "$WORK/tests/python"
    printf '#!/bin/sh\necho old\n' > "$WORK/scripts/gate.sh"
    # Written with printf, not a heredoc: bats rewrites every line starting with
    # @test as it loads THIS file, heredoc bodies included, so a heredoc would
    # ship the fixture a bats_test_begin function and no test for bats to find.
    printf '%s\n' \
        '@test "gate says new" {' \
        '    grep -q new "$BATS_TEST_DIRNAME/../../scripts/gate.sh"' \
        '}' > "$WORK/tests/shell/test_gate.bats"
    printf 'def test_ok():\n    assert True\n' > "$WORK/tests/python/test_ok.py"
    git -C "$WORK" add src/feature.cpp scripts/gate.sh tests/shell/test_gate.bats tests/python/test_ok.py
    git -C "$WORK" commit -qm gate
    BASE=$(git -C "$WORK" rev-parse HEAD)
    printf '#!/bin/sh\necho new\n' > "$WORK/scripts/gate.sh"
    stub_tests_that_detect
    run mutate
    contains "scripts/gate.sh" "$output"
    contains "[tooling]" "$output"
    contains "killed" "$output"
    [ "$status" -eq 0 ]
}

# --- comment/whitespace-only hunks ----------------------------------------
#
# Reverting a comment is a mutant no test can ever kill, so it lands in the
# tally as a survivor and reads as real debt while having cost a compile and a
# whole-program link to get there. The script drops those hunks up front.
#
# The risk is the opposite error: skipping a hunk that DOES change behaviour,
# which would hide exactly what this gate exists to find. That is why the
# classifier strips comments with a real scanner instead of matching on the
# shape of a line, and why the tests below are mostly the cases where a
# shape-matching heuristic would be wrong.

# Re-point the fixture at a base/changed pair of our own.
reset_to() {
    printf '%s' "$1" > "$WORK/src/feature.cpp"
    git -C "$WORK" add src/feature.cpp
    git -C "$WORK" commit -qm rebase --allow-empty
    BASE=$(git -C "$WORK" rev-parse HEAD)
    printf '%s' "$2" > "$WORK/src/feature.cpp"
}

@test "a comment-only hunk is skipped, not reported as a survivor" {
    stub_tests_that_ignore
    reset_to 'int f(int n) {
    // old note
    return n + 1;
}
' 'int f(int n) {
    // new note
    return n + 1;
}
'
    run mutate
    [ "$status" -eq 0 ]
    contains "comment/whitespace only" "$output"
    [[ "$output" != *"SURVIVED"* ]]
}

@test "a changed string that merely looks like a comment is still mutated" {
    stub_tests_that_ignore
    reset_to 'const char* k() { return "// one"; }
' 'const char* k() { return "// two"; }
'
    run mutate
    [ "$status" -eq 1 ]
    [[ "$output" == *"SURVIVED"* ]]
}

# --- diff base ------------------------------------------------------------
#
# The base decides what the run is ABOUT. Taking main when the branch was cut
# from a release branch hands the run everything that release branch has done
# since the two diverged, as though it were the change under test: dozens of
# foreign hunks, a build each, and verdicts about other people's code. Most come
# back `uncompilable`, which is correctly not a kill, so nothing about the output
# says "wrong base" -- it just reads as a stubborn change.
#
# The fixture below is that shape in miniature: a trunk and a release branch that
# both moved after they parted, and a feature branch cut from each in turn. A run
# measured against the wrong one of the two carries the other's work, which is
# what these tests look for.

two_trunks() {
    git -C "$WORK" branch -M main
    git -C "$WORK" checkout -q -b release/1.0
    printf 'int r(void) { return 10; }\n' > "$WORK/src/rel.cpp"
    git -C "$WORK" add src/rel.cpp
    git -C "$WORK" commit -qm "release-only work"
    git -C "$WORK" checkout -q main
    printf 'int m(void) { return 1; }\n' > "$WORK/src/trunk.cpp"
    git -C "$WORK" add src/trunk.cpp
    git -C "$WORK" commit -qm "trunk work"
    git -C "$WORK" checkout -q -b fix/on-release release/1.0
}

@test "a branch cut from a release branch measures against it, not against main" {
    stub_tests_that_detect
    two_trunks
    run mutate_auto --list-only
    [ "$status" -eq 0 ]
    contains "release/1.0" "${lines[0]}"
    # The release branch's own work is not this branch's change.
    lacks "src/rel.cpp" "$output"
    contains "1 hunk(s) to mutate" "$output"
}

@test "a branch cut from main is not dragged back to an older release branch" {
    # Preference order alone would answer release/1.0 here, and be wrong: this
    # branch forked from main long after release/1.0 parted from it. Only the
    # nearest fork point tells the two apart.
    stub_tests_that_detect
    two_trunks
    git -C "$WORK" checkout -q -b feature/from-main main
    run mutate_auto --list-only
    [ "$status" -eq 0 ]
    contains "with main" "${lines[0]}"
    lacks "src/trunk.cpp" "$output"
    contains "1 hunk(s) to mutate" "$output"
}

@test "on the trunk itself, the base is the pushed tip and not HEAD" {
    # A branch is not its own fork point: main forks from main at HEAD, and a
    # base of HEAD narrows the run to uncommitted work. Committing straight onto
    # main is how this tree is often worked, and that commit has to stay in its
    # own mutation run.
    stub_tests_that_detect
    git -C "$WORK" branch -M main
    git -C "$WORK" config remote.origin.url .
    git -C "$WORK" config remote.origin.fetch '+refs/heads/*:refs/remotes/origin/*'
    git -C "$WORK" update-ref refs/remotes/origin/main HEAD     # the pushed tip
    printf 'int local(void) { return 3; }\n' > "$WORK/src/local.cpp"
    git -C "$WORK" add src/local.cpp
    git -C "$WORK" commit -qm "committed straight onto main"
    run mutate_auto --list-only
    [ "$status" -eq 0 ]
    contains "origin/main" "${lines[0]}"
    contains "src/local.cpp" "$output"
}

