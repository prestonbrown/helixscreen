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

@test "setup links build/ under HELIX_BUILD_ROOT when set, else makes a plain directory" {
    WT=linked
    run_setup HELIX_BUILD_ROOT="$ROOT"
    [ "$(readlink "$MAIN/.worktrees/linked/build")" = "$ROOT/linked" ]
    [ -d "$ROOT/linked/obj" ]
    rm -rf "$ROOT"/*
    WT=plain
    run_setup HELIX_BUILD_ROOT=
    [ -d "$MAIN/.worktrees/plain/build" ]
    [ ! -L "$MAIN/.worktrees/plain/build" ]
    [ -z "$(ls -A "$ROOT")" ]
}

@test "HELIX_BUILD_ROOT set: a stale target marked for this worktree is emptied first" {
    WT=stale
    mkdir -p "$ROOT/stale/obj"
    printf '%s' "$(realpath "$MAIN")/.worktrees/stale" > "$ROOT/stale/.helix-build-owner"
    echo old > "$ROOT/stale/obj/other-branch.o"
    echo old > "$ROOT/stale/leftover"
    run_setup HELIX_BUILD_ROOT="$ROOT"
    [ -L "$MAIN/.worktrees/stale/build" ]
    [ ! -e "$ROOT/stale/obj/other-branch.o" ]
    [ ! -e "$ROOT/stale/leftover" ]
}

@test "setup refuses a build root it cannot safely use, touching nothing" {
    local name owner says
    while IFS='|' read -r name owner says; do
        echo "row: $name"
        WT=$name
        local root="$ROOT"
        if [ "$name" = missing ]; then
            root="$ROOT/missing"
        else
            mkdir -p "$ROOT/$name"
            echo precious > "$ROOT/$name/data"
            [ -z "$owner" ] || printf '%s' "$owner" > "$ROOT/$name/.helix-build-owner"
        fi
        run_setup HELIX_BUILD_ROOT="$root"
        [ "$status" -ne 0 ] && [ ! -e "$MAIN/.worktrees/$name/build" ] || { echo "row: $name: accepted: $output"; return 1; }
        [ -z "$says" ] || contains "$says" "$output"
        [ "$name" = missing ] || [ "$(cat "$ROOT/$name/data")" = precious ] || { echo "row: $name: touched"; return 1; }
    done <<'ROWS'
missing||
unmarked||marker
sibling|/elsewhere/clone/.worktrees/sibling|another worktree
ROWS
}

make_linked_worktree() {
    git -C "$MAIN" worktree add -q -b "feature/$1" "$MAIN/.worktrees/$1"
}

mark_target() {
    printf '%s' "$2" > "$1/.helix-build-owner"
}

@test "teardown removes the scratch target of a build/ symlink under the root" {
    make_linked_worktree gone
    mkdir -p "$ROOT/gone/obj"
    mark_target "$ROOT/gone" "$(realpath "$MAIN")/.worktrees/gone"
    ln -s "$ROOT/gone" "$MAIN/.worktrees/gone/build"
    run env HELIX_BUILD_ROOT="$ROOT" "$MAIN/scripts/teardown-worktree.sh" gone --into main
    [ "$status" -eq 0 ]
    [ ! -e "$ROOT/gone" ]
    [ -d "$ROOT" ]
}

@test "teardown removes no build/ target that is not this worktree's own under the root" {
    local name target owner env
    mkdir -p "$BATS_TEST_TMPDIR/elsewhere" "$ROOT"
    while IFS='|' read -r name target owner env; do
        eval "target=$target owner=$owner env=$env"
        make_linked_worktree "$name"
        mkdir -p "$target"
        echo keep > "$target/file-$name"
        [ -z "$owner" ] || mark_target "$target" "$owner"
        ln -s "$target" "$MAIN/.worktrees/$name/build"
        run env HELIX_BUILD_ROOT="$env" "$MAIN/scripts/teardown-worktree.sh" "$name" --into main
        [ -e "$target/file-$name" ] || { echo "row: $name: removed $target"; return 1; }
    done <<'ROWS'
outside|$BATS_TEST_TMPDIR/elsewhere||$ROOT
rootlink|$ROOT||$ROOT
unset|$ROOT/unset||
mismatch|$ROOT/mismatch|/elsewhere/clone/.worktrees/mismatch|$ROOT
nomark|$ROOT/nomark||$ROOT
renamed|$ROOT/othername|$(realpath $MAIN)/.worktrees/renamed|$ROOT
ROWS
}
