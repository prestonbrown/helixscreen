#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The claim store belongs to the repository, not to whichever worktree is asking.
#
# A session asking "is main free?" is almost never standing in main, so a store
# anchored per-worktree would answer FREE for a tree another session is holding,
# and would let a second `take` succeed on top of the first. An advisory lock is
# allowed to be ignored; it is not allowed to fail open.

load helpers

CLAIM="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/helix-claim"

setup() {
    unset HELIX_CLAIM_DIR
    MAIN="$BATS_TEST_TMPDIR/mainrepo"
    LINKED="$MAIN/.worktrees/feat"
    mkdir -p "$MAIN"
    cd "$MAIN" || return 1
    git init -q .
    git config user.email t@example.com
    git config user.name tester
    echo a > f.txt
    git add f.txt
    git commit -qm base --no-verify
    git worktree add -q -b feat "$LINKED"
    # An owner that outlives the test body, so the claim reads LIVE throughout.
    sleep 120 &
    OWNER=$!
}


@test "take from a linked worktree refuses a claim the main tree holds" {
    "$CLAIM" take worktree:mainrepo "held by main" --pid "$OWNER" >/dev/null
    cd "$LINKED"
    run "$CLAIM" take worktree:mainrepo "second session"
    [ "$status" -ne 0 ]
    contains "REFUSED" "$output"
}

# A failed take is loud; an unconditional release is silent on both sides. It hands
# the lock to whoever asked and never tells the holder, so release refuses a claim a
# different live process holds.

@test "release refuses a claim another live session holds" {
    "$CLAIM" take worktree:mainrepo "held by another" --pid "$OWNER" >/dev/null
    run "$CLAIM" release worktree:mainrepo
    [ "$status" -eq 1 ]
    contains "REFUSED" "$output"
    run "$CLAIM" check worktree:mainrepo
    [ "$status" -eq 1 ]
}

@test "release still clears a stale claim, which teardown-worktree depends on" {
    sleep 60 &
    dead=$!
    "$CLAIM" take worktree:mainrepo "dead owner" --pid "$dead" >/dev/null
    kill "$dead" 2>/dev/null
    wait "$dead" 2>/dev/null || true
    run "$CLAIM" release worktree:mainrepo
    [ "$status" -eq 0 ]
    contains "RELEASED" "$output"
}

# build: and worktree: name the same tree
#
# Two prefixes, one directory. Storing them under separate files let one
# session hold build: while editing and another take worktree: and read FREE -
# the fail-open this tool exists to prevent, with only git's own "local changes
# would be overwritten" left to catch it.

@test "worktree: is refused while another session builds the same tree" {
    "$CLAIM" take build:mainrepo "peer build" --pid "$OWNER" >/dev/null
    run "$CLAIM" take worktree:mainrepo "my merge" --pid 1
    [ "$status" -ne 0 ]
    contains "REFUSED" "$output"
    contains "peer build" "$output"
}

@test "build: is refused while another session writes the same tree" {
    "$CLAIM" take worktree:mainrepo "peer merge" --pid "$OWNER" >/dev/null
    run "$CLAIM" take build:mainrepo "my build" --pid 1
    [ "$status" -ne 0 ]
    contains "REFUSED" "$output"
    contains "peer merge" "$output"
}

# A subagent runs as a descendant of the session that holds worktree:<tree>.
# It is the same owner, so its own build: take must not be refused.
@test "a descendant of the worktree: holder may take build: on the same tree" {
    run bash -c '
        "$1" take worktree:mainrepo "parent session" --pid $$ >/dev/null || exit 10
        bash -c '"'"'"$1" take build:mainrepo "subagent build"'"'"' _ "$1"
        rc=$?
        "$1" release worktree:mainrepo >/dev/null
        exit $rc' _ "$CLAIM"
    [ "$status" -eq 0 ]
    contains "CLAIMED build:" "$output"
}

# A process reparented to init (a detached `( make land-gate ) &` whose shell
# exited) has no ancestor to match, but it still carries its session's id. The
# id stands for the session only on a claim the session itself owns: one taken
# with --session, whose pid is the long-lived `claude` process.

# session_holder <resource> [env assignments...]: a stand-in `claude` process
# takes <resource> with --session and stays alive, so the claim reads LIVE.
session_holder() {
    local res=$1; shift
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    ln -sf "$(command -v bash)" "$BATS_TEST_TMPDIR/fakebin/claude"
    env "$@" "$BATS_TEST_TMPDIR/fakebin/claude" -c \
        '"$1" take "$2" "session edit" --session >/dev/null || exit 1; exec sleep 120' \
        _ "$CLAIM" "$res" &
    SESSION_HOLDER=$!
    local i
    for i in $(seq 100); do
        "$CLAIM" check "$res" >/dev/null 2>&1 || return 0
        sleep 0.05
    done
    echo "session holder never claimed $res" >&2
    return 1
}

teardown() {
    [ -n "${OWNER:-}" ] && kill "$OWNER" 2>/dev/null
    [ -n "${SESSION_HOLDER:-}" ] && kill "$SESSION_HOLDER" 2>/dev/null
    return 0
}

@test "a non-ancestor carrying a session-owned holder's id is the same owner" {
    session_holder worktree:mainrepo HELIX_SESSION_ID=sess-x
    run env HELIX_SESSION_ID=sess-x "$CLAIM" take build:mainrepo "gate" --pid 1
    [ "$status" -eq 0 ]
    contains "CLAIMED build:" "$output"
}

@test "a pid-owned holder with the caller's session id is not the same owner" {
    # A gate's build: claim, and a subagent of the same session taking the tree
    # under it: sharing an id must not let it write under a live build.
    HELIX_SESSION_ID=sess-x "$CLAIM" take build:mainrepo "gate" --pid "$OWNER" >/dev/null
    run env HELIX_SESSION_ID=sess-x "$CLAIM" take worktree:mainrepo "subagent edit" --pid 1
    [ "$status" -ne 0 ]
    contains "REFUSED" "$output"
}

@test "a claim is HELD when checked from a directory outside any repository" {
    # The script sits in the repo; the caller does not. $PWD must never name the registry.
    mkdir -p "$MAIN/scripts"
    cp "$CLAIM" "$MAIN/scripts/helix-claim"
    "$MAIN/scripts/helix-claim" take device:cc1 "held" --pid "$OWNER" >/dev/null
    OUTSIDE="$BATS_TEST_TMPDIR/not-a-repo"
    mkdir -p "$OUTSIDE"
    cd "$OUTSIDE"
    run "$MAIN/scripts/helix-claim" check device:cc1
    [ "$status" -eq 1 ]
    contains "held" "$output"
    [ ! -e "$OUTSIDE/.helix-claims" ]
}

