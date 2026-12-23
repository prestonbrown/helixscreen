#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# so does one the case only compares or marks FIXED_TMP_OK.
# Meta-tests for scripts/check_test_tmp_paths.py: a test must not name a /tmp
# path that another test process can name too. The shards of a parallel run are

GATE="scripts/check_test_tmp_paths.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    load helpers
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"
    mkdir -p "$WORK/tests/unit" "$WORK/tests/test_helpers"
}

gate() {
    run python3 "$REPO_ROOT/$GATE" --root "$WORK"
}

# Writes $1 to $2 (a path under tests/) and runs the gate.
source_is() {
    mkdir -p "$WORK/$(dirname "$2")"
    printf '%s\n' "$1" > "$WORK/$2"
    gate
}

@test "flags a fixture path a case builds at a fixed path under /tmp" {
    source_is 'void case_body() {
    const std::string page = "/tmp/helix_page_test.html";
    std::ofstream out(page);
}' tests/unit/test_page.cpp
    [ "$status" -eq 1 ]
    contains "tests/unit/test_page.cpp:2: /tmp/helix_page_test.html" "$output"
    contains "tests/CLAUDE.md" "$output"
}
