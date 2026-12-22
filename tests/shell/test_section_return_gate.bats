#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Catch2 discovers a SECTION only when a run of the test case passes its macro.
# A return inside a section ends the run first, so every later sibling SECTION
# is never discovered and never runs, and the case still passes.
#
# Fixture tests of the section-returns rule of scripts/check_source_rules.py;
# the verdict over tests/ is qc_test_lint's (lint_section_returns in
# scripts/code_lint.sh).

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
}

section_return_offenders() {
    python3 scripts/check_source_rules.py --rule section-returns "$@"
}

@test "the gate flags a return that hides a later sibling section" {
    local f="${BATS_TEST_TMPDIR}/hides.cpp"
    cat > "$f" <<'SHAPES'
TEST_CASE("flat") {
    SECTION("refused") {
        CHECK(a);
        return;
    }
    setup_more();
    SECTION("accepted") { CHECK(b); }
}
TEST_CASE("nested") {
    SECTION("outer") {
        SECTION("inner last") {
            if (x) { return; }
        }
    }
    SECTION("outer sibling") {}
}
TEST_CASE("behind a block") {
    WHEN("first") { return; }
    if (y) {
        THEN("second") {}
    }
}
TEST_CASE("dynamic") {
    DYNAMIC_SECTION("d" << 1) {
        return;
    }
    DYNAMIC_SECTION("d" << 2) {}
}
SHAPES
    run section_return_offenders "$f"
    [ "$status" -eq 1 ]
    [ "${#lines[@]}" -eq 4 ] || fail "expected 4 findings, got: $output"
    contains "hides.cpp:4:" "$output"
    contains "hides.cpp:12:" "$output"
    contains "hides.cpp:18:" "$output"
    contains "hides.cpp:25:" "$output"
}

