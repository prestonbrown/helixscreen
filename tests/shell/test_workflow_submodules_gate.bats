#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_workflow_submodules.py - the gate over workflow
# jobs that depend on patched submodules.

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

@test "a bare apply-patches, a missing submodule init or a bare docker-run make fails the gate" {
    local fixture want
    while IFS='|' read -r fixture want; do
        ROOT=$(make_fixture "$BATS_TEST_DIRNAME/fixtures/workflow_submodules_$fixture.yml")
        run bash -c "cd '$ROOT' && python3 '$GATE'"
        [ "$status" -eq 1 ] && grep -q -- "$want" <<<"$output" || { echo "row $fixture: $output"; return 1; }
    done <<'ROWS'
bare_apply|without HELIX_PATCHES_FROM_CLEAN=1
no_init|missing
docker_bare|a make inside `docker run`
ROWS
}
