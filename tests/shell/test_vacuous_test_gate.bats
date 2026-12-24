#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_vacuous_tests.py — the gate that reads a Catch2
# XML report and reports assertions that cannot fail.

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

@test "a truncated report is an error, not a clean bill of health" {
    printf '<?xml version="1.0"?>\n<Catch2TestRun name="t">\n  <TestCase name="x">\n' > "$WORK/l.xml"
    run python3 "$GATE" "$WORK/l.xml" --list
    [ "$status" -eq 2 ]
}
