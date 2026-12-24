#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for fork_assertion_offenders (scripts/code_lint.sh): a Catch2
# assertion a forked child evaluates corrupts the parent's report.

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    # shellcheck source=scripts/code_lint.sh
    . scripts/code_lint.sh
}

@test "the gate flags assertions a forked child would evaluate" {
    local f="${BATS_TEST_TMPDIR}/fork_shapes.cpp"
    cat > "$f" <<'SHAPES'
TEST_CASE("a") {
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        _exit(0);
    }
}
TEST_CASE("b") {
    const pid_t child = fork();
    CHECK_FALSE(child < 0);

    if (child == 0) {
        if (setsid() < 0) {
            _exit(98);
        }
        INFO("in the child");
        _exit(0);
    }
    REQUIRE(child > 0);
}
SHAPES
    run fork_assertion_offenders "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 3 ] || fail "expected 3 findings, got: $output"
    contains 'INFO("in the child")' "$output"
    contains "REQUIRE(pid >= 0)" "$output"
    contains "CHECK_FALSE(child < 0)" "$output"
}

@test "the lint reads every fork() under tests/ and fails closed when it finds none" {
    local root="$BATS_TEST_TMPDIR/root"
    mkdir -p "$root/tests/unit"
    cd "$root" || return 1
    run lint_fork_assertions
    [ "$status" -eq 1 ]
    contains "found no fork()" "$output"

    printf 'TEST_CASE("a") {\n    pid_t pid = fork();\n    REQUIRE(pid >= 0);\n    if (pid == 0) {\n        _exit(0);\n    }\n}\n' \
        > tests/unit/test_forks.cpp
    run lint_fork_assertions
    [ "$status" -eq 1 ]
    contains "tests/unit/test_forks.cpp:3:" "$output"
}
