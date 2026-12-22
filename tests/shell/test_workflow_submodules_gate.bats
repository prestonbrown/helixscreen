#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_workflow_submodules.py - the gate over workflow
# jobs that depend on patched submodules.
#
# Two rules: a job running the bats suite must initialize submodules and apply
# patches (test_lvgl_event_code_gate.bats copies a file only a patched checkout
# has), and every `make apply-patches` command in any job must run with
# HELIX_PATCHES_FROM_CLEAN=1 - a CI runner is a fresh clone, where a patch that
# can neither apply nor reverse is dead, not shadowed, and must fail the job
# rather than warn into a build missing the patch. The flag counts on the make
# invocation or as workflow/job-level `env:`; a run string is judged command by
# command, so a flagged apply cannot bless an unflagged sibling.
#
# A make inside `docker run` is a third rule, because neither form reaches it:
# workflow env stops at the container boundary, so the docker command has to
# forward the flag with `-e` - and a no-value `-e` reads the runner's
# environment, which the env must therefore set.

load helpers

GATE="$BATS_TEST_DIRNAME/../../scripts/check_workflow_submodules.py"

make_fixture() {
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/wf"
    rm -rf "$ROOT"
    mkdir -p "$ROOT/.github/workflows" "$ROOT/.github/actions/init-submodules"
    printf 'name: init\nruns:\n  using: composite\n  steps: []\n' \
        > "$ROOT/.github/actions/init-submodules/action.yml"
    cp "$1" "$ROOT/.github/workflows/ci.yml"
    echo "$ROOT"
}

@test "an unflagged apply-patches step fails the gate" {
    ROOT=$(make_fixture "$BATS_TEST_DIRNAME/fixtures/workflow_submodules_bare_apply.yml")
    run bash -c "cd '$ROOT' && python3 '$GATE'"
    [ "$status" -eq 1 ]
    grep -q 'without HELIX_PATCHES_FROM_CLEAN=1' <<<"$output"
}

@test "a shell-suite job without submodule init still fails the gate" {
    ROOT=$(make_fixture "$BATS_TEST_DIRNAME/fixtures/workflow_submodules_no_init.yml")
    run bash -c "cd '$ROOT' && python3 '$GATE'"
    [ "$status" -eq 1 ]
    grep -q 'missing' <<<"$output"
}

@test "a docker-run make without the flag passthrough fails the gate" {
    # Workflow env does not cross the container boundary, so neither the env
    # form nor a flag on a sibling plain-make step can cover this build.
    ROOT=$(make_fixture "$BATS_TEST_DIRNAME/fixtures/workflow_submodules_docker_bare.yml")
    run bash -c "cd '$ROOT' && python3 '$GATE'"
    [ "$status" -eq 1 ]
    grep -q 'a make inside `docker run`' <<<"$output"
    grep -q 'container boundary' <<<"$output"
    # The command is joined across its continuations, so the error shows one
    # docker invocation, not a fragment of it.
    grep -q 'helixscreen/toolchain-k1' <<<"$output"
}

