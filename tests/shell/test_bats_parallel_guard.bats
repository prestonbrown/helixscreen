#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The tests in a file share that file's state and run one at a time. bats -j
# without --no-parallelize-within-files runs them together, and one test's
# teardown deletes what the next one is using. setup_suite.bash refuses such a
# run by name, and a run whose TMPDIR is relative, since every test's scratch
# directory is built under it and the tests change directory. Each case runs the real bats on a small file, with this suite's
# setup file, in an environment of its own.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    SUITE="$PWD/tests/shell/setup_suite.bash"
    FIXTURE="$PWD/tests/shell/fixtures/parallel-guard/two-tests.bats"
}

# The real bats on the fixture, with none of the enclosing run's per-test
# variables: the nested run names its own tests and directories.
nested_bats() {
    run env -u BATS_TEST_TMPDIR -u BATS_TEST_NAME -u BATS_TEST_FILENAME -u BATS_SUITE_TEST_NUMBER \
        -u BATS_TEST_NUMBER -u BATS_TEST_TRY_NUMBER -u BATS_FILE_TMPDIR -u BATS_SUITE_TMPDIR \
        bats --setup-suite-file "$SUITE" "$@" "$FIXTURE"
}

@test "a run that parallelizes within files is refused by name, before any test" {
    nested_bats -j 2
    [ "$status" -ne 0 ] || fail "a within-file-parallel run was not refused: $output"
    contains "not ok 1 setup_suite" "$output"
    contains "running the tests inside each file in parallel" "$output"
    contains "--no-parallelize-within-files" "$output"
    # Nothing of the file ran: the run stopped at the suite's setup.
    ! printf '%s\n' "$output" | grep -qE '^ok [0-9]'
}

@test "the same run with --no-parallelize-within-files is let through" {
    nested_bats -j 2 --no-parallelize-within-files
    [ "$status" -eq 0 ] || fail "$output"
    contains "ok 1 the first test" "$output"
    contains "ok 2 the second test" "$output"
}

@test "a run whose TMPDIR is relative is refused by name, before any test" {
    cd "$BATS_TEST_TMPDIR" || return 1
    mkdir rel-tmp
    TMPDIR=rel-tmp nested_bats
    [ "$status" -ne 0 ] || fail "a relative-TMPDIR run was not refused: $output"
    contains "not ok 1 setup_suite" "$output"
    contains "under a relative path (rel-tmp/bats-run-" "$output"
    ! printf '%s\n' "$output" | grep -qE '^ok [0-9]'
}

@test "a run whose --tempdir is relative is refused, naming that directory" {
    cd "$BATS_TEST_TMPDIR" || return 1
    nested_bats --tempdir rel-run
    [ "$status" -ne 0 ] || fail "a relative --tempdir run was not refused: $output"
    contains "not ok 1 setup_suite" "$output"
    contains "under a relative path (rel-run)" "$output"
    ! printf '%s\n' "$output" | grep -qE '^ok [0-9]'
}

@test "a serial run is not asked for the flag" {
    nested_bats
    [ "$status" -eq 0 ] || fail "$output"
    contains "ok 1 the first test" "$output"
    contains "ok 2 the second test" "$output"
    lacks "parallelize-within" "$output"
}
