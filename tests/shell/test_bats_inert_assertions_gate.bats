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

# catches

@test "flags a bare mid-body [[ ]]" {
    fixture a.bats <<'EOF'
%TEST% "t" {
    [[ "$output" == *"needle"* ]]
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 1 ]
    contains "a.bats:2" "$output"
}

@test "flags a mid-body (( )) - arithmetic is exempt from errexit too" {
    fixture b.bats <<'EOF'
%TEST% "t" {
    (( count == 2 ))
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 1 ]
    contains "b.bats:2" "$output"
}

@test "flags a mid-body ! [[ ]] - the bang is exempt as well" {
    fixture c.bats <<'EOF'
%TEST% "t" {
    ! [[ "$output" == *"gone"* ]]
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 1 ]
    contains "c.bats:2" "$output"
}

@test "flags a mid-body [[ ]] that carries a trailing comment" {
    fixture d.bats <<'EOF'
%TEST% "t" {
    [[ "$output" == *"needle"* ]]   # why this matters
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 1 ]
    contains "d.bats:2" "$output"
}

@test "a brace inside a heredoc does not end the body early and hide a site" {
    fixture e.bats <<'EOF'
%TEST% "t" {
    cat > "$f" <<'CPP'
namespace helix {
void f() {
    int local = 1;
}
}
CPP
    [[ "$output" == *"needle"* ]]
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 1 ]
    contains "e.bats:9" "$output"
}

@test "a brace inside a multi-line quoted string does not hide a site either" {
    fixture f.bats <<'EOF'
%TEST% "t" {
    f=$(fixture probe.cpp 'namespace helix {
void g() {
}
}')
    [[ "$output" == *"needle"* ]]
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 1 ]
    contains "f.bats:6" "$output"
}

@test "counts every site in a body, not just the first" {
    fixture g.bats <<'EOF'
%TEST% "t" {
    [[ "$output" == *"one"* ]]
    [[ "$output" == *"two"* ]]
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 1 ]
    contains "g.bats:2" "$output"
    contains "g.bats:3" "$output"
}

# quiet

@test "silent on a [[ ]] that is the last statement of its body" {
    fixture h.bats <<'EOF'
%TEST% "t" {
    [ "$status" -eq 0 ]
    [[ "$output" == *"needle"* ]]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "h.bats" "$output"
}

@test "silent on [[ ]] || fail" {
    fixture i.bats <<'EOF'
%TEST% "t" {
    [[ "$output" == *"needle"* ]] || fail "no needle"
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "i.bats" "$output"
}

@test "silent on a || fail carried onto a continuation line" {
    fixture j.bats <<'EOF'
%TEST% "t" {
    [[ "$output" == *"a"*"b"* ]] \
        || fail "not both"
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "j.bats" "$output"
}

@test "silent on [[ ]] || { ...; return 1; }" {
    fixture k.bats <<'EOF'
%TEST% "t" {
    [[ "$output" == *"needle"* ]] || {
        echo "no needle"
        return 1
    }
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "k.bats" "$output"
}

@test "silent on control flow - && continue and && skip" {
    fixture l.bats <<'EOF'
%TEST% "t" {
    while read -r line; do
        [[ -z "$line" ]] && continue
        [[ "$line" == \#* ]] && continue
    done <<< "$output"
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "l.bats" "$output"
}

@test "silent on a [[ ]] used as an if condition" {
    fixture m.bats <<'EOF'
%TEST% "t" {
    if [[ "$output" == *"needle"* ]]; then
        echo found
    fi
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "m.bats" "$output"
}

@test "silent on the accumulate-into-a-variable form" {
    fixture n.bats <<'EOF'
%TEST% "t" {
    local problems=""
    [[ "$output" == *LINKED* ]] || problems="${problems}link did not run; "
    [[ "$output" != *FAIL* ]] || problems="${problems}it failed; "
    [ -z "$problems" ] || { echo "$problems"; false; }
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "n.bats" "$output"
}

@test "silent on a [[ ]] that only appears inside a heredoc body" {
    fixture o.bats <<'EOF'
%TEST% "t" {
    cat > "$stub" <<'SH'
#!/usr/bin/env bash
[[ "$1" == "--flag" ]]
echo done
SH
    [ "$status" -eq 0 ]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "o.bats" "$output"
}

@test "silent on POSIX [ ] and on contains/lacks" {
    fixture p.bats <<'EOF'
%TEST% "t" {
    [ "$status" -eq 0 ]
    contains "needle" "$output"
    lacks "gone" "$output"
    [ -f "$file" ]
}
EOF
    gate
    [ "$status" -eq 0 ]
    lacks "p.bats" "$output"
}

# coverage

# wiring
#
# A gate nobody runs is a file. The pre-commit hook, the pre-push hook and the
# Code Quality workflow all reach it through quality-checks.sh, so the wiring
# is pinned the same way the other gates pin theirs.

# --staged-only content
#
# --staged-only picks its file SET from `git diff --cached`, but must read
# each file's STAGED content (the index blob), not the working tree. Stage a
# violation and then revert the working file to something clean, and a gate
# that reads the working tree reports nothing while the bad blob commits.

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_bats_inert_assertions.py"

setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/bats-inert-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p tests/shell
    printf '#!/usr/bin/env bats\n@test "clean" {\n    [ -f foo ]\n}\n' > tests/shell/foo.bats
    git add -A && git commit -qm base
}

