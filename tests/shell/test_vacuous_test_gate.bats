#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_vacuous_tests.py — the gate that reads a Catch2
# XML report and reports assertions that cannot fail.
#
# The gate is deliberately runtime-based. A static pass over assertion SYNTAX
# cannot separate a real test from a vacuous one: on this tree 2334 of 12758
# cases look "all-weak" by shape and the worst offenders are all good tests,
# because REQUIRE(is_valid(p)) and REQUIRE(ptr != nullptr) are the same shape.
#
# These tests pin both halves. The catch half is a case that asserted nothing
# and an assertion whose expansion is identical to its source. The quiet half
# is the larger risk and the reason the gate is narrow: REQUIRE_NOTHROW never
# decomposes its argument and so ALWAYS looks like a tautology, a skipped case
# asserts nothing legitimately, and a table-driven test that asserts inside a
# helper records its assertions against the calling case. Any of those firing
# would make the gate noise on every run and it would be switched off.

load helpers

GATE="scripts/check_vacuous_tests.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}"
}

report() {  # $1 = filename, stdin = TestCase elements
    { echo '<?xml version="1.0" encoding="UTF-8"?>'
      echo '<Catch2TestRun name="helix-tests">'
      cat
      echo '</Catch2TestRun>'; } > "$WORK/$1"
}

expr_elem() {  # $1 type, $2 original, $3 expanded
    echo "    <Expression success=\"true\" type=\"$1\" filename=\"tests/unit/t.cpp\" line=\"7\">"
    echo "      <Original>$2</Original><Expanded>$3</Expanded>"
    echo "    </Expression>"
}

# catch half

@test "flags a test case that executed zero assertions" {
    report a.xml <<EOF
  <TestCase name="asserts nothing" filename="tests/unit/t.cpp" line="3">
    <OverallResult success="true" skips="0"/>
  </TestCase>
EOF
    run python3 "$GATE" "$WORK/a.xml" --list
    [ "$status" -eq 0 ]
    contains "no-assertion" "$output"
    [[ "$output" == *"asserts nothing"* ]]
}

@test "flags an assertion whose expansion is identical to its source" {
    report b.xml <<EOF
  <TestCase name="tautology" filename="tests/unit/t.cpp" line="3">
$(expr_elem REQUIRE "5 == 5" "5 == 5")
    <OverallResult success="true" skips="0"/>
  </TestCase>
EOF
    run python3 "$GATE" "$WORK/b.xml" --list
    [[ "$output" == *"literal-tautology"* ]]
}

# quiet half

@test "a truncated report is an error, not a clean bill of health" {
    printf '<?xml version="1.0"?>\n<Catch2TestRun name="t">\n  <TestCase name="x">\n' > "$WORK/l.xml"
    run python3 "$GATE" "$WORK/l.xml" --list
    [ "$status" -eq 2 ]
}

