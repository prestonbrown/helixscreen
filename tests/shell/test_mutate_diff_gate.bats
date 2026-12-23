#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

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

    stub_pytest_installed
}

catch2_fail_cmd() {
    printf '%s\n' \
        'echo "tests/unit/test_feature.cpp:11: FAILED:"' \
        'echo "  REQUIRE( f(0) == 2 )"' \
        'echo "assertions: 1 | 1 failed"'
}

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

# A stub suite that passes either way — a test that does not detect the change.
stub_tests_that_ignore() {
    printf '#!/usr/bin/env bash\nexit 0\n' > "$WORK/build/bin/helix-tests"
    chmod +x "$WORK/build/bin/helix-tests"
}

mutate() { ( cd "$WORK" && python3 scripts/mutate_diff.py --base "$BASE" --shards 1 "$@" ); }

# No --base: the script has to work out for itself what this branch was cut from.
mutate_auto() { ( cd "$WORK" && python3 scripts/mutate_diff.py --shards 1 "$@" ); }

@test "a hunk a test detects is reported killed and CLEAN, and the tree is left as it was" {
    stub_tests_that_detect
    before=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    run mutate
    [ "$status" -eq 0 ]
    contains "killed" "$output"
    lacks "SURVIVED" "$output"
    contains "VERDICT: CLEAN" "$output"
    [ "$before" = "$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)" ]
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

@test "a build that fails for the mutant is uncompilable and INCOMPLETE, never a kill" {
    # A compiler error says nothing about whether a test would notice the change.
    stub_tests_that_detect
    printf 'test-build:\n\t@grep -q NEW_BEHAVIOR src/feature.cpp\n' > "$WORK/Makefile"
    before=$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)
    run mutate
    [ "$status" -eq 3 ]
    contains "uncompilable" "$output"
    lacks "killed" "$output"
    contains "VERDICT: INCOMPLETE" "$output"
    lacks "VERDICT: CLEAN" "$output"
    [ "$before" = "$(sha256sum "$WORK/src/feature.cpp" | cut -d' ' -f1)" ]
}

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
    run mutate --timeout 1.5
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
