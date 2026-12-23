#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_test_order_dependence.py — the gate that finds
# tests which pass only because of what ran before them.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"; mkdir -p "$WORK/scripts" "$WORK/build/bin"
    cp "$REPO_ROOT/scripts/check_test_order_dependence.py" "$REPO_ROOT/scripts/catch2_xml_source.py" \
        "$REPO_ROOT/scripts/catch2_shard_tests.py" "$WORK/scripts/"
    git -C "$WORK" init -q
    git -C "$WORK" config user.email t@t
    git -C "$WORK" config user.name t
    git -C "$WORK" commit -q --allow-empty -m base
}

# Full-suite report: $1/$2 are the "success" values for case A / case B.
full_report() {
    cat > "$WORK/full.xml" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<Catch2TestRun name="t">
  <TestCase name="case A" filename="tests/unit/test_x.cpp" line="1">
    <OverallResult success="$1" skips="0"/>
  </TestCase>
  <TestCase name="case B" filename="tests/unit/test_x.cpp" line="9">
    <OverallResult success="$2" skips="0"/>
  </TestCase>
</Catch2TestRun>
EOF
}

# Stub binary: emits an isolated report where case A takes $1 and case B $2.
stub_binary() {
    cat > "$WORK/build/bin/helix-tests" <<EOF
#!/usr/bin/env bash
out=""
while [ \$# -gt 0 ]; do
  case "\$1" in --out) out="\$2"; shift 2;; -f) spec="\$2"; shift 2;; *) shift;; esac
done
cp "\$spec" "$WORK/last-spec.txt" 2>/dev/null || true
cat > "\$out" <<XML
<?xml version="1.0" encoding="UTF-8"?>
<Catch2TestRun name="t">
  <TestCase name="case A" filename="tests/unit/test_x.cpp" line="1">
    <OverallResult success="$1" skips="0"/>
  </TestCase>
  <TestCase name="case B" filename="tests/unit/test_x.cpp" line="9">
    <OverallResult success="$2" skips="0"/>
  </TestCase>
</Catch2TestRun>
XML
EOF
    chmod +x "$WORK/build/bin/helix-tests"
}

gate() { ( cd "$WORK" && python3 scripts/check_test_order_dependence.py full.xml --jobs 1 "$@" ); }

@test "passes in suite, fails alone is reported order-dependent" {
    full_report true true
    stub_binary false true
    run gate --list
    contains "order-dependent" "$output"
    [[ "$output" == *"case A"* ]]
}

@test "consistent results are not flagged, and a suite-only failure is pollution" {
    full_report true true
    stub_binary true true
    run gate --list
    [ "$status" -eq 0 ]
    contains "findings: 0" "$output"
    full_report false true
    run gate --list
    contains "pollution" "$output"
}

@test "an isolated run that produces nothing is surfaced, not read as clean" {
    full_report true true
    printf '#!/usr/bin/env bash\nexit 0\n' > "$WORK/build/bin/helix-tests"
    chmod +x "$WORK/build/bin/helix-tests"
    run gate --list
    contains "not-run" "$output"
    [[ "$output" != *"order-dependent"* ]]
}

ev() { echo "$(cd "$WORK" && pwd -P)/order-dependence-evidence/tests_unit_test_x.cpp"; }

@test "a name Catch2's --input-file reader would drop or mangle is escaped" {
    cat > "$WORK/full.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<Catch2TestRun name="t">
  <TestCase name="#1127 seeding state costs no extra bytes" filename="tests/unit/test_x.cpp" line="1">
    <OverallResult success="true" skips="0"/>
  </TestCase>
  <TestCase name="a root with permissions &quot;r&quot; is not writable" filename="tests/unit/test_x.cpp" line="9">
    <OverallResult success="true" skips="0"/>
  </TestCase>
</Catch2TestRun>
EOF
    stub_binary true true
    rm -f "$WORK/last-spec.txt"
    run gate --list
    [ -f "$WORK/last-spec.txt" ]
    # A line the reader treats as a comment never reaches the spec parser, and a
    # spec file with every line commented out is no filter at all.
    if grep -q '^#' "$WORK/last-spec.txt"; then
        echo "spec line still begins with # - Catch2 drops it" >&2
        return 1
    fi
    grep -qF '"#1127 seeding state' "$WORK/last-spec.txt"
    grep -q 'permissions \\"r\\" is not writable' "$WORK/last-spec.txt"
}

