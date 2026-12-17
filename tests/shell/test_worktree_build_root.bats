#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# HELIX_BUILD_ROOT: setup-worktree.sh makes a worktree's build/ a symlink onto a
# separate drive, and teardown-worktree.sh removes that target, only when it is
# strictly inside the root.
#
# The fixture is a tiny repo carrying a copy of scripts/. Setup runs far enough
# to settle build/ and then fails on pieces the fixture lacks (patches, a Makefile),
# so these tests read the filesystem and ignore the exit status.

REPO="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"

setup() {
    load helpers
    MAIN="$BATS_TEST_TMPDIR/mainrepo"
    ROOT="$BATS_TEST_TMPDIR/scratch"
    mkdir -p "$MAIN/lib/x" "$ROOT"
    cd "$MAIN" || return 1
    git init -q -b main .
    git config user.email t@example.com
    git config user.name tester
    echo y > lib/x/f
    printf "/build\n" > .gitignore
    printf '[submodule "lib/x"]\n\tpath = lib/x\n\turl = http://example.invalid/x\n' > .gitmodules
    cp -r "$REPO/scripts" scripts
    git add lib .gitmodules .gitignore scripts
    git commit -qm base
}

run_setup() {
    run env "$@" bash scripts/setup-worktree.sh "feature/$WT"
}

@test "HELIX_BUILD_ROOT set: build/ is a symlink to <root>/<worktree name>" {
    WT=linked
    run_setup HELIX_BUILD_ROOT="$ROOT"
    [ -L "$MAIN/.worktrees/linked/build" ]
    [ "$(readlink "$MAIN/.worktrees/linked/build")" = "$ROOT/linked" ]
    [ -d "$ROOT/linked/obj" ]
}

@test "HELIX_BUILD_ROOT set: a stale target of the same name is emptied first" {
    WT=stale
    mkdir -p "$ROOT/stale/obj"
    echo old > "$ROOT/stale/obj/other-branch.o"
    echo old > "$ROOT/stale/leftover"
    run_setup HELIX_BUILD_ROOT="$ROOT"
    [ -L "$MAIN/.worktrees/stale/build" ]
    [ ! -e "$ROOT/stale/obj/other-branch.o" ]
    [ ! -e "$ROOT/stale/leftover" ]
}

@test "HELIX_BUILD_ROOT unset: build/ is a plain directory" {
    WT=plain
    run_setup HELIX_BUILD_ROOT=
    [ -d "$MAIN/.worktrees/plain/build" ]
    [ ! -L "$MAIN/.worktrees/plain/build" ]
    [ -z "$(ls -A "$ROOT")" ]
}

@test "HELIX_BUILD_ROOT that is not a directory is refused" {
    WT=bad
    run_setup HELIX_BUILD_ROOT="$ROOT/missing"
    [ "$status" -ne 0 ]
    [ ! -e "$MAIN/.worktrees/bad/build" ]
}

make_linked_worktree() {
    git -C "$MAIN" worktree add -q -b "feature/$1" "$MAIN/.worktrees/$1"
}

@test "teardown removes the scratch target of a build/ symlink under the root" {
    make_linked_worktree gone
    mkdir -p "$ROOT/gone/obj"
    ln -s "$ROOT/gone" "$MAIN/.worktrees/gone/build"
    run env HELIX_BUILD_ROOT="$ROOT" "$MAIN/scripts/teardown-worktree.sh" gone --into main
    [ "$status" -eq 0 ]
    [ ! -e "$ROOT/gone" ]
    [ -d "$ROOT" ]
}

@test "teardown never removes a build/ target outside the root" {
    make_linked_worktree outside
    OUT="$BATS_TEST_TMPDIR/elsewhere"
    mkdir -p "$OUT"
    echo keep > "$OUT/file"
    ln -s "$OUT" "$MAIN/.worktrees/outside/build"
    run env HELIX_BUILD_ROOT="$ROOT" "$MAIN/scripts/teardown-worktree.sh" outside --into main
    [ -e "$OUT/file" ]
}

@test "teardown never removes the root itself" {
    make_linked_worktree rootlink
    echo keep > "$ROOT/file"
    ln -s "$ROOT" "$MAIN/.worktrees/rootlink/build"
    run env HELIX_BUILD_ROOT="$ROOT" "$MAIN/scripts/teardown-worktree.sh" rootlink --into main
    [ -e "$ROOT/file" ]
}

@test "teardown with HELIX_BUILD_ROOT unset leaves a symlink target alone" {
    make_linked_worktree unset
    mkdir -p "$ROOT/unset"
    ln -s "$ROOT/unset" "$MAIN/.worktrees/unset/build"
    run env HELIX_BUILD_ROOT= "$MAIN/scripts/teardown-worktree.sh" unset --into main
    [ -d "$ROOT/unset" ]
}
