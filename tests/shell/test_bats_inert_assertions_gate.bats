#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_bats_inert_assertions.py - the gate that finds
# assertions bash 3.2 swallows.
#
# Both halves matter and the quiet half matters more. The suite is ~600
# legitimate `[[ ]]` in final position; a gate that flagged those would be
# switched off within a day, and the four honoured-but-not-final forms below
# (|| fail, || { }, && continue, || problems=) are all in real use.
#
# The catch half is written as fixtures rather than assertions about the tree,
# so the gate's contract does not move when the tree does.

load helpers

GATE="scripts/check_bats_inert_assertions.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/probe"
    rm -rf "$WORK"; mkdir -p "$WORK"
}

# $1 = filename, stdin = file body.
#
# bats rewrites any line starting with `@test` into its own function form
# BEFORE the file runs, and it does that inside heredocs too - so a fixture
# spelling `@test` literally would reach disk as `bats_test_function ...` and
# the gate would correctly find no test bodies in it. Fixtures write %TEST%
# and it is restored here.
fixture() {
    sed 's/^%TEST%/@test/' > "$WORK/$1"
}

gate() { run python3 "$GATE" --list "$WORK"; }

# One file holds every shape. The flagged ones are a bare mid-body [[ ]], (( ))
# and ! [[ ]] (all exempt from errexit), one with a trailing comment, sites after
# a heredoc or a quoted string that holds braces, and a second site in one body.
# Every other [[ ]] is honored and must stay unlisted: a gate that flags those
# gets switched off.
@test "lists every swallowed assertion and no honored one" {
    fixture all.bats <<'EOF'
%TEST% "bare, arithmetic, negated, commented, two in a body" {
    [[ "$output" == *"needle"* ]]
    (( count == 2 ))
    ! [[ "$output" == *"gone"* ]]
    [[ "$output" == *"needle"* ]]   # why this matters
    [ "$status" -eq 0 ]
}
%TEST% "after a heredoc and a quoted string with braces" {
    cat > "$f" <<'CPP'
namespace helix {
void f() {
    int local = 1;
}
[[ "$1" == "--flag" ]]
}
CPP
    [[ "$output" == *"needle"* ]]
    g=$(fixture probe.cpp 'namespace helix {
void g() {
}
}')
    [[ "$output" == *"needle"* ]]
    [ "$status" -eq 0 ]
}
%TEST% "honored forms" {
    [[ "$output" == *"needle"* ]] || fail "no needle"
    [[ "$output" == *"a"*"b"* ]] \
        || fail "not both"
    [[ "$output" == *"needle"* ]] || {
        echo "no needle"
        return 1
    }
    while read -r line; do
        [[ -z "$line" ]] && continue
    done <<< "$output"
    if [[ "$output" == *"needle"* ]]; then
        echo found
    fi
    [[ "$output" == *LINKED* ]] || problems="${problems}link did not run; "
    [[ "$output" != *FAIL* ]] || problems="${problems}it failed; "
    [ "$status" -eq 0 ]
    contains "needle" "$output"
    [[ "$output" == *"needle"* ]]
}
EOF
    gate
    [ "$status" -eq 1 ]
    local got
    got=$(grep -o 'all\.bats:[0-9]*' <<<"$output" | cut -d: -f2 | sort -n | tr '\n' ' ')
    [ "$got" = "2 3 4 5 17 22 " ] || { echo "listed lines: $got"; echo "$output"; return 1; }
}
