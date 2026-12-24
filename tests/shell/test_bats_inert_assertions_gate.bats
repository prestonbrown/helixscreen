#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-test for scripts/check_bats_inert_assertions.py, which finds assertions
# bash 3.2 swallows.

load helpers

GATE="scripts/check_bats_inert_assertions.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/probe"
    rm -rf "$WORK"; mkdir -p "$WORK"
}

# $1 = filename, stdin = body. bats rewrites a line starting `@test` even inside
# a heredoc, so fixtures write %TEST%.
fixture() {
    sed 's/^%TEST%/@test/' > "$WORK/$1"
}

gate() { run python3 "$GATE" --list "$WORK"; }

# Bare mid-body [[ ]], (( )) and ! [[ ]] are flagged, also after a heredoc or a
# quoted string holding braces; every honored form stays unlisted.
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
