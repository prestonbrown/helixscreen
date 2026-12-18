#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# make flake-hunt and its dispatcher: what the target hands over, and where the
# hunt runs. The hunt itself is tested in tests/python/test_flake_hunt.py.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    CALLS="$BATS_TEST_TMPDIR/calls"
    : > "$CALLS"
}

# The flake-hunt recipe from mk/tests.mk, run on its own in a scratch Makefile
# with a stand-in dispatcher that prints what it was given.
dispatcher_stub() {
    local dir="$BATS_TEST_TMPDIR/mkfrag"
    mkdir -p "$dir/scripts"
    printf '#!/bin/sh\necho "dispatcher $*"\n' > "$dir/scripts/flake-hunt.sh"
    chmod +x "$dir/scripts/flake-hunt.sh"
}

@test "make flake-hunt hands the dispatcher its defaults" {
    dispatcher_stub
    run run_mk_fragment mk/tests.mk '^FLAKE_RUNS' flake-hunt
    [ "$status" -eq 0 ] || fail "$output"
    contains "dispatcher --runs 6 --shards 216 --at-once 36 --filter ~[.] ~[slow]" "$output"
    lacks "--seed" "$output"
}

@test "make flake-hunt passes its overrides and anything in FLAKE_ARGS" {
    dispatcher_stub
    run run_mk_fragment mk/tests.mk '^FLAKE_RUNS' flake-hunt FLAKE_RUNS=2 FLAKE_SEED=7 \
        FLAKE_AT_ONCE=4 FLAKE_ARGS=--dry-run
    [ "$status" -eq 0 ] || fail "$output"
    contains "dispatcher --runs 2 --shards 216 --at-once 4 --filter ~[.] ~[slow] --seed 7 --dry-run" "$output"
}

# A repository holding the dispatcher and stand-ins for what it calls: the
# test-host runner logs its arguments and fails, the hunt logs its own.
repo_with_stubs() {
    local repo="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$repo/scripts"
    cp scripts/flake-hunt.sh "$repo/scripts/"
    printf '#!/bin/sh\necho "host $*" >> "%s"\nexit 7\n' "$CALLS" > "$repo/scripts/test-host-run.sh"
    {
        printf 'import os, sys\n'
        printf 'with open(os.environ["CALLS"], "a") as f:\n'
        printf '    f.write("here " + " ".join(sys.argv[1:]) + "\\n")\n'
    } > "$repo/scripts/flake_hunt.py"
    chmod +x "$repo/scripts/"*
    (cd "$repo" && git init -q)
    echo "$repo"
}

@test "with a test host the hunt runs there, after a build" {
    local repo
    repo=$(repo_with_stubs)
    run bash -c "cd '$repo' && CALLS='$CALLS' && HELIX_TEST_HOST=zeus.example scripts/flake-hunt.sh --runs 2"
    [ "$status" -eq 7 ]
    contains "running on the test host (zeus.example)" "$output"
    grep -qx "host exec --build -- python3 scripts/flake_hunt.py --runs 2" "$CALLS"
    lacks "here " "$(cat "$CALLS")"
}

@test "FLAKE_LOCAL=1 runs the hunt here, test host or not" {
    local repo
    repo=$(repo_with_stubs)
    run bash -c "cd '$repo' && export CALLS='$CALLS' && FLAKE_LOCAL=1 HELIX_TEST_HOST=zeus.example scripts/flake-hunt.sh --runs 2 --seed 5"
    [ "$status" -eq 0 ] || fail "$output"
    grep -qx "here --runs 2 --seed 5" "$CALLS"
    lacks "host " "$(cat "$CALLS")"
}

@test "without a test host the hunt runs here" {
    local repo
    repo=$(repo_with_stubs)
    run bash -c "cd '$repo' && export CALLS='$CALLS' && HELIX_TEST_HOST= scripts/flake-hunt.sh"
    [ "$status" -eq 0 ] || fail "$output"
    grep -qx "here " "$CALLS"
}

@test "outside a repository the dispatcher refuses" {
    run bash -c "cd '$BATS_TEST_TMPDIR' && '$REPO_ROOT/scripts/flake-hunt.sh'"
    [ "$status" -eq 2 ]
    # The dispatcher's own refusal: nothing was started to fail in its place.
    lacks "can't open file" "$output"
}

@test "the nightly runs the hunt" {
    run grep -n 'make flake-hunt' .github/workflows/nightly.yml
    [ "$status" -eq 0 ]
}
