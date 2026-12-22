#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_comment_archaeology.py — the ratchet keeping commit
# SHAs out of comments.
#
# Comments explain the code as it is; how it got here belongs in the commit message,
# where git blame surfaces it on demand. A SHA in a comment also rots, because the
# commit it names can be squashed or rebased away.
#
# Only the objective half of that rule is gated. Phrasing is judgment and stays with
# the reviewer; a SHA either resolves in this repository or it does not.
#
# The quiet half is the harder half here: hex appears throughout this tree in colour
# literals, content hashes and identifiers, and a gate that flagged those would be
# noise and would get switched off. Precision comes from asking git to resolve the
# token rather than pattern-matching it.

load helpers

GATE="scripts/check_comment_archaeology.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$ROOT/src"
    # A real commit in this repository, and a hex string that is not one.
    REAL_SHA="$(git rev-parse --short=9 HEAD)"
    printf '0 src/clean.cpp\n' > "$ROOT/base.txt"
    printf 'int clean() { return 0; } // nothing to see\n' > "$ROOT/src/clean.cpp"
}

run_gate() {
    run python3 "$GATE" --repo-root "$ROOT" --baseline "$ROOT/base.txt"
}

# the quiet half

# the catch half

@test "flags a real commit SHA in a comment" {
    printf '// Guard added by %s, do not remove.\nint x;\n' "$REAL_SHA" \
        > "$ROOT/src/clean.cpp"
    run_gate
    [ "$status" -eq 1 ]
    contains "cites a commit SHA" "$output"
    [[ "$output" == *"clean.cpp"* ]]
}

# the ratchet

# history phrases, added lines
#
# The phrase check reads only lines a change adds, in a scratch repository: a staged
# edit for the commit hook, a committed range for the full run. Every phrase on the
# list was measured against the tree for prose that is present tense; the quiet cases
# below are the shapes that measurement turned up.

phrase_repo() {
    unset GIT_DIR GIT_INDEX_FILE GIT_WORK_TREE GIT_PREFIX
    REPO="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    mkdir -p "$REPO/src" "$REPO/scripts"
    git -C "$REPO" init -q
    git -C "$REPO" config user.email t@example.com
    git -C "$REPO" config user.name t
    printf 'int f() { return 0; }\n' > "$REPO/src/a.cpp"
    printf '#!/bin/sh\necho hi\n' > "$REPO/scripts/a.sh"
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm base
}

# Appends $1 to src/a.cpp, stages it, runs the staged check.
stage_cpp() {
    printf '%s\n' "$1" >> "$REPO/src/a.cpp"
    git -C "$REPO" add src/a.cpp
    run python3 "$GATE" --repo-root "$REPO" --staged
}

@test "phrases: each history phrase on an added comment line fails" {
    phrase_repo
    local line
    for line in \
        '// It used to scan the whole cache.' \
        '// This used to be gated on the flag.' \
        '// Pre-fix, the drain ran over freed widgets.' \
        '// The old code returned "default" here.' \
        '// Before the fix this path matched nothing.' \
        '// before this fix the tooltip stayed armed' \
        '// This fixes the bug where the panel froze.' \
        '// The timeout was changed to 5s.' \
        '// Every BoxTurtle as of 2026-07-29 falls through.'; do
        git -C "$REPO" reset -q --hard
        stage_cpp "$line"
        [ "$status" -eq 1 ] || fail "not flagged: $line ($output)"
        contains "src/a.cpp:2" "$output"
    done
}

