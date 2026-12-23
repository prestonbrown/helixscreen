#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# .githooks/lib/sync-index-to-head.sh (post-commit): after a pathspec commit whose
# pre-commit reformatted a file, the path reads clean. It only ever sets an index
# entry to HEAD's blob, so other edits stay.

load helpers

REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"

setup() {
    FIX="$BATS_TEST_TMPDIR/sync"
    mkdir -p "$FIX/.githooks/lib"
    cd "$FIX" || return 1
    git init -q .
    git config user.email t@example.com
    git config user.name tester
    cp "$REPO_ROOT/.githooks/post-commit" .githooks/
    cp "$REPO_ROOT/.githooks/lib/sync-index-to-head.sh" .githooks/lib/
    # A formatter that appends a marker to f.txt and stages it, as qc_phase2 does.
    printf '#!/bin/sh\n[ -f f.txt ] && sed -i "s/$/ fmt/" f.txt && git add f.txt\nexit 0\n' \
        > .githooks/pre-commit
    chmod +x .githooks/pre-commit .githooks/post-commit .githooks/lib/sync-index-to-head.sh
    git config core.hooksPath "$FIX/.githooks"
    echo base > f.txt
    echo other > g.txt
    git add f.txt g.txt
    git commit -qm base --no-verify
}

@test "a path the pre-commit hook reformatted reads clean after a pathspec commit" {
    echo edited > f.txt
    git commit -qm edit -- f.txt
    [ "$(cat f.txt)" = "edited fmt" ]
    [ "$(git show HEAD:f.txt)" = "edited fmt" ]
    run git status --porcelain -- f.txt
    [ -z "$output" ] || fail "f.txt still reads '$output'"
    [ "$(git rev-parse :f.txt)" = "$(git rev-parse HEAD:f.txt)" ]
}

@test "a committed path edited again on disk keeps its index entry" {
    # The formatter rewrites the file after the commit content is fixed, so the
    # working tree differs from HEAD; nothing about that path may change.
    printf '#!/bin/sh\nsed -i "s/$/ fmt/" f.txt && git add f.txt && echo late >> f.txt\nexit 0\n' \
        > .githooks/pre-commit
    echo edited > f.txt
    git commit -qm edit -- f.txt
    [ "$(git rev-parse :f.txt)" != "$(git rev-parse HEAD:f.txt)" ]
    run git diff HEAD -- f.txt
    contains "+late" "$output"
}

@test "a staged change to a path the commit did not touch is untouched" {
    echo staged > g.txt
    git add g.txt
    staged_blob="$(git rev-parse :g.txt)"
    printf 'other\n' > g.txt
    echo edited > f.txt
    git commit -qm edit -- f.txt
    [ "$(git rev-parse :g.txt)" = "$staged_blob" ]
}
