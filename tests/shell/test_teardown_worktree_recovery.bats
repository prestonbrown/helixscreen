#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/teardown-worktree.sh resolves its target by combining a filesystem
# path guess with a check against `git worktree list --porcelain`. When a
# worktree's OWN .git pointer is already gone - a previous teardown that got
# partway through rm -rf before root-owned leftovers (a docker build, say)
# stopped it - every `git -C "$WT_ABS"` call in the script discovers upward
# past that missing pointer and silently answers for whatever repository it
# finds next, which for a worktree living under the main tree is the main
# tree itself. The script then reports the main tree's branch and uncommitted
# files as the worktree's own, and --force on it attempts to delete the main
# tree's own checked-out branch - saved only by git's own refusal to delete
# a branch checked out somewhere.
#
# These tests pin that a worktree missing its .git pointer is refused with a
# clear message naming only its own leftover files, never the main repo's,
# and that a normal teardown (no corruption) still completes.

SCRIPT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/teardown-worktree.sh"

setup() {
    load helpers
    MAIN="$BATS_TEST_TMPDIR/mainrepo"
    mkdir -p "$MAIN"
    cd "$MAIN" || return 1
    git init -q -b master .
    git config user.email t@example.com
    git config user.name tester
    echo hello > README.md
    echo '.cache/' > .gitignore
    git add README.md .gitignore
    git commit -qm base --no-verify
}

make_worktree() {
    local name="$1"
    mkdir -p "$MAIN/.worktrees"
    git worktree add -q -b "feature/$name" "$MAIN/.worktrees/$name"
}

# A branch made by setup-worktree.sh tracks origin/<default>, and `git branch -d`
# checks containment in that ref. It moves only on a fetch or on a push made by
# remote NAME, so these two cases pin the difference between a ref that is merely
# stale and work that is genuinely not on the remote.
make_remote_worktree() {
    local name="$1"
    REMOTE_PATH="$BATS_TEST_TMPDIR/remote.git"
    git init -q --bare -b master "$REMOTE_PATH"
    git -C "$MAIN" remote add origin "$REMOTE_PATH"
    git -C "$MAIN" push -q origin master
    mkdir -p "$MAIN/.worktrees"
    git -C "$MAIN" worktree add -q -b "feature/$name" "$MAIN/.worktrees/$name" origin/master
    echo work > "$MAIN/.worktrees/$name/work.txt"
    git -C "$MAIN/.worktrees/$name" add work.txt
    git -C "$MAIN/.worktrees/$name" commit -qm work --no-verify
    git -C "$MAIN" merge -q --no-ff -m merge "feature/$name"
}

@test "a worktree missing its .git pointer is refused, not misattributed to the main tree" {
    make_worktree broken
    echo leftover > "$MAIN/.worktrees/broken/leftover.txt"
    rm -f "$MAIN/.worktrees/broken/.git"

    # Untracked and never committed, so it exists ONLY in the main tree's own
    # working directory - never checked out into any worktree. A script that
    # escapes to the main tree via `git -C <worktree> status` would report it;
    # one that does not can never mention it.
    echo only-in-main-tree > "$MAIN/main-tree-uncommitted.txt"

    run "$SCRIPT" broken --into master
    [ "$status" -ne 0 ]

    # The whole point: never names the main tree's own state.
    lacks "main-tree-uncommitted.txt" "$output"
    lacks "branch:   master" "$output"

    # It does explain what is actually left in the worktree.
    contains "leftover.txt" "$output"
    contains "no .git of its own" "$output"

    # Refusing must not have touched anything - directory and registration
    # are both still there for the operator (or --force) to act on.
    [ -d "$MAIN/.worktrees/broken" ]
    run git -C "$MAIN" worktree list --porcelain
    contains ".worktrees/broken" "$output"

    # And the main tree's own untracked marker is still just sitting there -
    # nothing tried to report on it, let alone touch it.
    [ -f "$MAIN/main-tree-uncommitted.txt" ]
}

@test "--force finishes a worktree missing its .git pointer without touching the main tree's branch" {
    make_worktree broken2
    echo leftover > "$MAIN/.worktrees/broken2/leftover.txt"
    rm -f "$MAIN/.worktrees/broken2/.git"

    run "$SCRIPT" broken2 --into master --force
    [ "$status" -eq 0 ]

    # Recovery mode skips branch cleanup outright rather than guess at
    # containment from a repo it can no longer safely query - it must never
    # even ATTEMPT a branch deletion.
    lacks "Deleting branch" "$output"

    [ ! -d "$MAIN/.worktrees/broken2" ]
    run git -C "$MAIN" worktree list --porcelain
    lacks ".worktrees/broken2" "$output"

    # The main tree's own branch and tracked file are untouched.
    run git -C "$MAIN" branch --show-current
    contains "master" "$output"
    [ -f "$MAIN/README.md" ]

    run git -C "$MAIN" branch --list "feature/broken2"
    contains "feature/broken2" "$output"
}

@test "an unregistered directory is refused, never treated as a worktree" {
    mkdir -p "$BATS_TEST_TMPDIR/not-a-worktree"
    run "$SCRIPT" "$BATS_TEST_TMPDIR/not-a-worktree" --into master
    [ "$status" -ne 0 ]
    contains "does not list that path as a worktree" "$output"
}

@test "the main tree itself is refused even when named directly" {
    run "$SCRIPT" "$MAIN" --into master
    [ "$status" -ne 0 ]
    contains "that is the main tree" "$output"
}

# submodule pointers
#
# .git/modules/<name> is common to every worktree, so initializing a submodule
# inside one aims that shared core.worktree at it. Teardown has to aim it back
# at the main checkout before deleting the directory, or every other worktree
# symlinking that submodule fails `git status` with "cannot chdir". The two
# module depths carry different ../ runs and are restored independently, and a
# pointer aimed anywhere else is not the script's to touch.

fake_module_pointer() {
    mkdir -p "$MAIN/.git/modules/$1"
    printf '[core]\n\tworktree = %s\n' "$2" > "$MAIN/.git/modules/$1/config"
}

module_pointer() {
    git config --file "$MAIN/.git/modules/$1/config" --get core.worktree
}

@test "a submodule pointer aimed into the removed worktree is restored" {
    make_worktree doomed
    mkdir -p "$MAIN/lib/glm"
    fake_module_pointer glm "../../../.worktrees/doomed/lib/glm"
    run "$SCRIPT" doomed --into master
    [ "$status" -eq 0 ]
    [ "$(module_pointer glm)" = "../../../lib/glm" ]
}

# A tree whose owner is reading code rather than building runs no compiler, holds
# no commits and reports a clean status, so every other guard passes it. The
# advisory claim is the only signal that phase leaves behind.
make_claimed_worktree() {
    local name="$1"
    mkdir -p "$MAIN/scripts"
    cp "$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/helix-claim" "$MAIN/scripts/helix-claim"
    chmod +x "$MAIN/scripts/helix-claim"
    export HELIX_CLAIM_DIR="$BATS_TEST_TMPDIR/claims"
    make_worktree "$name"
    "$MAIN/scripts/helix-claim" take "worktree:$name" "reading code" >/dev/null 2>&1
}

@test "teardown refuses a worktree whose claim has a live owner" {
    make_claimed_worktree claimed
    run "$SCRIPT" claimed --into master
    [ "$status" -eq 1 ]
    contains "is claimed and its owner is alive" "$output"
    [ -d "$MAIN/.worktrees/claimed" ]
}

# A branch carrying commits of its own is what --force-branch exists for: git
# refuses -d on it, so the script must either keep it or discard it on request,
# and must never describe the discarding case as lossless.
make_diverged_worktree() {
    local name="$1"
    make_worktree "$name"
    echo diverged > "$MAIN/.worktrees/$name/own.txt"
    git -C "$MAIN/.worktrees/$name" add own.txt
    git -C "$MAIN/.worktrees/$name" commit -qm "work only on this branch" --no-verify
}

@test "a branch --into does not contain survives teardown by default" {
    make_diverged_worktree diverged
    run "$SCRIPT" diverged --into master
    [ "$status" -eq 0 ]
    contains "NOT contained" "$output"
    contains "--force-branch" "$output"
    run git -C "$MAIN" branch --list feature/diverged
    contains "feature/diverged" "$output"
}

# The busy guard finds processes by command name (make among them) and by cwd. A
# copy of sleep named make stands in for a build parked in a given directory. uutils is one binary that picks its tool
# from its own name, so a renamed copy of its sleep is no sleep: GNU's is gnusleep there.
park_fake_build() {
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cp "$(command -v gnusleep || command -v sleep)" "$BATS_TEST_TMPDIR/bin/make"
    (cd "$1" && exec "$BATS_TEST_TMPDIR/bin/make" 300) &
    PARKED_PID=$!
}

teardown() {
    if [[ -n "${PARKED_PID:-}" ]]; then kill "$PARKED_PID" 2>/dev/null || true; fi
}

@test "a build inside the worktree blocks teardown" {
    make_worktree doomed
    mkdir -p "$MAIN/.worktrees/doomed/sub"
    park_fake_build "$MAIN/.worktrees/doomed/sub"
    run "$SCRIPT" doomed --into master
    [ "$status" -ne 0 ]
    contains "processes are running inside that worktree" "$output"
    contains " $PARKED_PID" "$output"
    [ -d "$MAIN/.worktrees/doomed" ]
}

# The tree's mirror on the test host goes with it, best effort: a host that is
# unreachable must never stop a teardown, and with none configured nothing is asked.
stub_test_host_run() { # <exit code>
    mkdir -p "$MAIN/scripts"
    printf '#!/bin/sh\necho "$*" >> "%s"\nexit %s\n' "$BATS_TEST_TMPDIR/host-calls" "$1" > "$MAIN/scripts/test-host-run.sh"
    chmod +x "$MAIN/scripts/test-host-run.sh"
}

half_remove() {
    find "$1" -mindepth 1 -maxdepth 1 ! -name .git -exec rm -rf {} +
}

@test "a tree holding only .git is finished when its branch is contained in --into" {
    make_worktree half
    local wt="$MAIN/.worktrees/half"
    half_remove "$wt"
    run git -C "$wt" status --porcelain
    contains " D README.md" "$output"

    run "$SCRIPT" half --into master
    [ "$status" -eq 0 ]
    contains "half-removed tree" "$output"
    contains "Teardown complete" "$output"
    [ ! -d "$wt" ]
}

@test "a half-removed tree whose branch is not contained still refuses" {
    make_worktree halfwork
    local wt="$MAIN/.worktrees/halfwork"
    echo more > "$wt/more.txt"
    git -C "$wt" add more.txt
    git -C "$wt" commit -qm unmerged --no-verify
    half_remove "$wt"

    run "$SCRIPT" halfwork --into master
    [ "$status" -ne 0 ]
    contains "uncommitted change" "$output"
    [ -d "$wt" ]
}

@test "a half-removed tree with a lone deleted file among live ones is refused" {
    make_worktree live
    local wt="$MAIN/.worktrees/live"
    echo second > "$wt/second.txt"
    git -C "$wt" add second.txt
    git -C "$wt" commit -qm second --no-verify
    git -C "$MAIN" merge -q feature/live
    rm "$wt/README.md"
    run "$SCRIPT" live --into master
    [ "$status" -ne 0 ]
    contains "uncommitted change" "$output"
    [ -f "$wt/second.txt" ]
}

@test "deletions mixed with a staged modification are refused" {
    make_worktree mixed
    local wt="$MAIN/.worktrees/mixed"
    rm "$wt/.gitignore"
    echo more >> "$wt/README.md"
    git -C "$wt" add README.md
    run "$SCRIPT" mixed --into master
    [ "$status" -ne 0 ]
    contains "uncommitted change" "$output"
}

# A private submodule's git directory lives under the worktree's admin dir and
# outlives the deleted checkout; the commits in it are what a prune destroys.
# Builds one with a pushed commit (on a remote-tracking ref) and one on top.
make_module_gitdir() {
    local name="$1" unpushed="$2" admin src
    admin="$(git -C "$MAIN" rev-parse --path-format=absolute --git-common-dir)/worktrees/$name"
    src="$BATS_TEST_TMPDIR/modsrc-$name"
    mkdir -p "$src"
    git -C "$src" init -q -b main .
    git -C "$src" config user.email t@example.com
    git -C "$src" config user.name tester
    echo a > "$src/a.txt"; git -C "$src" add a.txt; git -C "$src" commit -qm pushed --no-verify
    git -C "$src" update-ref refs/remotes/origin/main HEAD
    if [ "$unpushed" = yes ]; then
        echo b > "$src/b.txt"; git -C "$src" add b.txt; git -C "$src" commit -qm unpushed-work --no-verify
    fi
    mkdir -p "$admin/modules/lib"
    mv "$src/.git" "$admin/modules/lib/helix-xml"
}

@test "unpushed commits in a submodule gitdir refuse the teardown while the checkout exists" {
    make_worktree withmod
    make_module_gitdir withmod yes
    run "$SCRIPT" withmod --into master
    [ "$status" -ne 0 ]
    contains "lib/helix-xml has 1 commit" "$output"
    contains "unpushed-work" "$output"
    [ -d "$MAIN/.worktrees/withmod" ]
}

@test "a half-removed tree cannot finish while its submodule gitdir holds unpushed commits" {
    make_worktree halfmod
    make_module_gitdir halfmod yes
    half_remove "$MAIN/.worktrees/halfmod"
    run "$SCRIPT" halfmod --into master
    [ "$status" -ne 0 ]
    contains "unpushed-work" "$output"
    [ -e "$MAIN/.worktrees/halfmod/.git" ]
}

