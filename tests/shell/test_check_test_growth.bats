#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# scripts/check_test_growth.sh: the tooling-test ceiling and the product/tooling table.

load helpers

@test "an unsorted test file, a stale row and tooling over its ceiling each fail" {
    local gate="$PWD/scripts/check_test_growth.sh" repo="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$repo/tests/shell" "$repo/moonraker-plugin" "$repo/server"
    cd "$repo"
    git init -q -b main
    git config user.email t@t && git config user.name t
    printf 'lines\t999\ntooling_lines\t1\nfast_seconds\t9\n' > tests/ceiling.tsv
    printf '1\tx\n' > tests/shard_weights.tsv
    printf 'a\nb\n' > tests/shell/tool.bats
    printf 'a\n' > tests/shell/unsorted.bats
    printf 'tests/shell/tool.bats\tMakefile\ntests/shell/gone.bats\tproduct\n' \
        > tests/shell/tooling-triggers.tsv
    git add . && git commit -qm base
    run "$gate" HEAD
    [ "$status" -eq 1 ]
    contains "tests/shell/unsorted.bats is in neither test group" "$output"
    contains "lists tests/shell/gone.bats, which does not exist" "$output"
    contains "tooling_lines 2, at most 1" "$output"
}
