#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/setup-worktree.sh — lib/ sharing policy.
#
# The script symlinks each lib/ submodule into the main tree so a worktree
# builds in seconds instead of recompiling ~GB of submodules. That is right for
# the submodules nothing rewrites, and wrong for the ones that are rewritten
# per branch: lib/helix-xml is ours and is edited directly, and lib/lvgl,
# lib/libhv and lib/lua are rewritten by patches/, which is per-branch. Sharing
# one checkout between branches that disagree about either is unsatisfiable —
# each tree's correct action invalidates the other's — so those get a private
# checkout per worktree.

load helpers

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    SCRIPT="scripts/setup-worktree.sh"
}

@test "helix-xml gets a private per-worktree checkout, not a symlink" {
    run grep -E '^LIB_PRIVATE_SUBMODULES=' "$SCRIPT"
    [ "$status" -eq 0 ]
    [[ "$output" == *'lib/helix-xml'* ]]
}

@test "every submodule patches/ rewrites gets a private checkout" {
    # A patched submodule left symlinked is the whole defect: patches/ is
    # per-branch and the checkout would not be, so one tree's reapply-patches
    # silently redefines what every other tree compiles.
    # The submodule each list belongs to is its <NAME>_DIR in the Makefile.
    patched=$(grep -oE '^[A-Z0-9]+_PATCHED_FILES' mk/patches.mk | sort -u)
    [ "$(wc -w <<<"$patched")" -ge 3 ] || return 1
    private=$(grep -E '^LIB_PRIVATE_SUBMODULES=' "$SCRIPT")
    for p in $patched; do
        path=$(sed -n "s/^${p%_PATCHED_FILES}_DIR := //p" Makefile)
        [ -n "$path" ] || { echo "no ${p%_PATCHED_FILES}_DIR in the Makefile" >&2; return 1; }
        [[ "$private" == *"\"$path\""* ]] || { echo "patched but shared: $path" >&2; return 1; }
    done
}

@test "--unlink does not touch private submodules" {
    # lib_submodule_paths feeds --unlink, which replaces each entry with an
    # EMPTY DIRECTORY. Applied to a real checkout that would discard any
    # uncommitted engine work in it.
    run bash -c "sed -n '/^lib_submodule_paths/,/^}/p' '$SCRIPT' | grep -c 'is_private_submodule'"
    [ "$output" -ge 1 ]
}

# --- main-tree resolution (prestonbrown/helixscreen#1350 fallout) -------------
#
# Every worktree carries its own scripts/, so running a worktree's copy made
# SCRIPT_DIR/.. resolve to that worktree and MAIN_TREE point at it. The lib/
# loop then rm -rf'd each real submodule and symlinked it to the path it had
# just deleted. Two agent worktrees lost their lib/ that way.

# --- the private checkout, end to end -----------------------------------------
#
# Everything above reads the script's text. These build a miniature repo with one
# submodule named lib/lvgl — a name LIB_PRIVATE_SUBMODULES covers — run the real
# script over it, and assert on what lands on disk.

# Builds $1/upstream (two commits) and $1/main (a repo with it at lib/lvgl),
# with just enough of the tree for the script to run. Echoes nothing; the caller
# uses $1/main.
build_fixture_repo() {
    local root="$1"
    git init -q "$root/upstream"
    git -C "$root/upstream" config user.email "t@example.invalid"
    git -C "$root/upstream" config user.name "t"
    mkdir -p "$root/upstream/src"
    echo "int v = 1;" > "$root/upstream/src/lv_thing.c"
    git -C "$root/upstream" add src/lv_thing.c
    git -C "$root/upstream" commit -qm first
    echo "int v = 2;" > "$root/upstream/src/lv_thing.c"
    git -C "$root/upstream" add src/lv_thing.c
    git -C "$root/upstream" commit -qm second

    git init -q "$root/main"
    git -C "$root/main" config user.email "t@example.invalid"
    git -C "$root/main" config user.name "t"
    mkdir -p "$root/main/scripts/lib" "$root/main/patches" "$root/main/mk"
    cp scripts/setup-worktree.sh "$root/main/scripts/"
    cp scripts/lib/worktree_lib.sh "$root/main/scripts/lib/"
    cp scripts/sync-worktree-mtimes.py "$root/main/scripts/"
    cp scripts/ccache-shared-config.sh "$root/main/scripts/"
    : > "$root/main/patches/.keep"
    # git refuses a file:// submodule unless the transport is allowed on the
    # command line; the repo-config form is not consulted for the inner clone.
    git -C "$root/main" -c protocol.file.allow=always submodule add -q "$root/upstream" lib/lvgl
    git -C "$root/main" add scripts patches .gitmodules lib/lvgl
    git -C "$root/main" commit -qm init
}

# A shared .git/modules/<name> gitdir has one core.worktree for every tree.
# --unlink leaves an empty directory git may initialize, which aims that pointer
# here; --relink puts the symlink back and must aim the pointer back too, or
# the main tree's `git status` depends on this worktree existing
# (prestonbrown/helixscreen#1621).
#
# lib/ftxui is a real shared submodule, so --relink leaves the worktree's
# lib/ftxui a symlink into the main tree by the time pointers are checked.
add_shared_submodule() {
    local root="$1"
    git -C "$root/main" -c protocol.file.allow=always submodule add -q "$root/upstream" lib/ftxui
    git -C "$root/main" commit -qm "shared submodule"
}

@test "--relink restores a shared submodule pointer aimed into the worktree" {
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    add_shared_submodule "$tmp"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build feat/relink
    [ "$status" -eq 0 ] || { echo "$output" >&2; return 1; }

    modules="$tmp/main/.git/modules"
    mkdir -p "$modules/spdlog"
    git config --file "$modules/lib/ftxui/config" core.worktree "../../../../.worktrees/relink/lib/ftxui"
    git config --file "$modules/spdlog/config" core.worktree "../../../lib/spdlog"

    cd "$tmp/main/.worktrees/relink" || return 1
    run bash scripts/setup-worktree.sh --relink
    [ "$status" -eq 0 ] || { echo "$output" >&2; return 1; }
    [ -L lib/ftxui ] || { echo "lib/ftxui is not a symlink" >&2; return 1; }

    [ "$(git config --file "$modules/lib/ftxui/config" core.worktree)" = "../../../../lib/ftxui" ]
    [ "$(git config --file "$modules/spdlog/config" core.worktree)" = "../../../lib/spdlog" ]
    cd / && rm -rf "$tmp"
}

@test "patching a private submodule leaves the main tree's copy alone" {
    # The property the whole change exists to create.
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build feat/iso
    [ "$status" -eq 0 ] || { echo "$output" >&2; return 1; }

    wt="$tmp/main/.worktrees/iso"
    echo "int v = 99;" > "$wt/lib/lvgl/src/lv_thing.c"
    run cat "$tmp/main/lib/lvgl/src/lv_thing.c"
    [ "$output" = "int v = 2;" ] || { echo "main tree was rewritten: $output" >&2; return 1; }

    # And the reverse: the main tree cannot rewrite the worktree's.
    echo "int v = 7;" > "$tmp/main/lib/lvgl/src/lv_thing.c"
    run cat "$wt/lib/lvgl/src/lv_thing.c"
    [ "$output" = "int v = 99;" ] || { echo "worktree was rewritten: $output" >&2; return 1; }
    rm -rf "$tmp"
}

@test "a private submodule is not marked skip-worktree, before or after migration" {
    # skip-worktree hides the symlink typechange for the shared submodules. On a
    # private checkout there is no typechange to hide, and the mark would instead
    # hide a real change of pinned revision from `git status`, `git add` and the
    # revision check — the one thing that has to stay visible.
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build feat/iso
    [ "$status" -eq 0 ] || { echo "$output" >&2; return 1; }

    wt="$tmp/main/.worktrees/iso"
    run git -C "$wt" ls-files -v lib/lvgl
    [[ "$output" != S* ]] || { echo "marked skip-worktree: $output" >&2; return 1; }

    # A worktree set up before the submodule became private carries the mark
    # already; re-running has to clear it, not leave it.
    git -C "$wt" update-index --skip-worktree lib/lvgl
    run bash "$tmp/main/scripts/setup-worktree.sh" --setup-only --no-build feat/iso
    [ "$status" -eq 0 ] || { echo "$output" >&2; return 1; }
    run git -C "$wt" ls-files -v lib/lvgl
    [[ "$output" != S* ]] || { echo "mark not cleared: $output" >&2; return 1; }
    rm -rf "$tmp"
}

@test "a branch whose patches differ gets a checkout free of the main tree's patches" {
    # The private checkout is copied from the main tree, applied patches and all.
    # reapply-patches resets only the files the BRANCH's patch list names, so a
    # patch only the main tree carries - one hunk edited, one file created - has to
    # be undone before it, or it ships in the branch's build.
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    main="$tmp/main"
    printf 'reapply-patches:\n\t@true\n' > "$main/Makefile"
    git -C "$main" add Makefile
    git -C "$main" commit -qm stub
    git -C "$main" branch rel

    cat > "$main/patches/lvgl_main_only.patch" <<'PATCH'
diff --git a/src/lv_thing.c b/src/lv_thing.c
--- a/src/lv_thing.c
+++ b/src/lv_thing.c
@@ -1 +1 @@
-int v = 2;
+int v = 3;
diff --git a/src/lv_new.c b/src/lv_new.c
new file mode 100644
--- /dev/null
+++ b/src/lv_new.c
@@ -0,0 +1 @@
+int n = 1;
PATCH
    git -C "$main" add patches/lvgl_main_only.patch
    git -C "$main" commit -qm "main-only patch"
    git -C "$main/lib/lvgl" apply "$main/patches/lvgl_main_only.patch"

    # A Mac's sed has no GNU extensions; --posix gives GNU sed the same limits.
    local real_sed
    real_sed=$(command -v sed)
    mock_command_script sed "if \"$real_sed\" --version >/dev/null 2>&1; then exec \"$real_sed\" --posix \"\$@\"; fi
exec \"$real_sed\" \"\$@\""

    run bash "$main/scripts/setup-worktree.sh" --base rel --no-build feat/back
    [ "$status" -eq 0 ] || { echo "$output" >&2; return 1; }

    wt="$main/.worktrees/back"
    run cat "$wt/lib/lvgl/src/lv_thing.c"
    [ "$output" = "int v = 2;" ] || { echo "main-only hunk survived: $output" >&2; return 1; }
    [ ! -e "$wt/lib/lvgl/src/lv_new.c" ] || { echo "main-only file survived" >&2; return 1; }

    # The main tree keeps its own patches.
    run cat "$main/lib/lvgl/src/lv_thing.c"
    [ "$output" = "int v = 3;" ] || { echo "main tree was rewritten: $output" >&2; return 1; }
    [ -e "$main/lib/lvgl/src/lv_new.c" ] || { echo "main tree lost its file" >&2; return 1; }
    rm -rf "$tmp"
}

@test "setup fails loudly when a private submodule is not at the pinned revision" {
    # A submodule at the wrong revision compiles, links, and is not the code the
    # branch describes. Nothing downstream reports it, so setup has to.
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build feat/iso
    [ "$status" -eq 0 ] || { echo "$output" >&2; return 1; }

    wt="$tmp/main/.worktrees/iso"
    first=$(git -C "$tmp/upstream" rev-list --max-parents=0 HEAD)
    git -C "$wt/lib/lvgl" checkout -q --detach "$first"

    run bash "$tmp/main/scripts/setup-worktree.sh" --setup-only --no-build feat/iso
    [ "$status" -ne 0 ] || { echo "accepted a wrong revision" >&2; echo "$output" >&2; return 1; }
    [[ "$output" == *"this branch pins"* ]] || { echo "$output" >&2; return 1; }
    rm -rf "$tmp"
}

@test "refuses to set up a worktree on top of the main tree, and destroys nothing" {
    tmp="$(mktemp -d)"
    git -C "$tmp" init -q
    git -C "$tmp" config user.email "t@example.invalid"
    git -C "$tmp" config user.name "t"
    mkdir -p "$tmp/lib/keepme" "$tmp/scripts/lib"
    echo "precious" > "$tmp/lib/keepme/file.txt"
    cp "$SCRIPT" "$tmp/scripts/setup-worktree.sh"
    cp scripts/lib/worktree_lib.sh "$tmp/scripts/lib/"
    git -C "$tmp" add lib scripts
    git -C "$tmp" commit -qm init

    # "." makes WORKTREE_PATH resolve to the main tree itself -- the shape that
    # deleted lib/. The guard must stop it before the symlink loop runs.
    cd "$tmp" || return 1
    run bash "$tmp/scripts/setup-worktree.sh" somebranch .

    [ "$status" -ne 0 ]
    contains "same directory" "$output"
    # The real assertion: the destructive path never executed.
    [ -f "$tmp/lib/keepme/file.txt" ]
    [ "$(cat "$tmp/lib/keepme/file.txt")" = "precious" ]
    rm -rf "$tmp"
}

# The compile database is inherited from the main tree and describes ITS branch.
# A source that exists there and not on the worktree's branch arrives as an entry
# naming a file that is not here, and quality-checks.sh hands every entry to
# clang++ — so the pre-push hook rejects a push over files the branch never had.
# Both halves have to be pruned: the build reassembles the JSON from the .ccj
# fragments, so cleaning only the JSON lets the next build restore the phantoms.

# --- an existing worktree is somebody's -----------------------------------------
#
# The default path is .worktrees/<last segment of the branch>, so a new branch
# can name a tree another session is working in. Every setup step rewrites what
# it finds there (private submodule patches reset, mtimes synced, build outputs
# pruned), so an existing directory stops the script unless it is a deliberate
# --setup-only of the same branch by a session that does not collide with a
# live claim on it.

# Stamps the existing tree's private submodule so a test can tell whether setup
# touched it.
mark_tree() {
    echo "int wip = 1;" > "$1/lib/lvgl/src/lv_thing.c"
}

@test "a new branch whose last segment names another branch's worktree is refused untouched" {
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build fix/shared-name
    [ "$status" -eq 0 ] || fail "first setup failed: $output"
    wt="$tmp/main/.worktrees/shared-name"
    mark_tree "$wt"

    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build test/shared-name
    [ "$status" -eq 1 ] || fail "a colliding branch was set up: $output"
    [[ "$output" == *"already holds branch 'fix/shared-name'"* ]] || fail "no reason given: $output"
    grep -q "wip" "$wt/lib/lvgl/src/lv_thing.c" || fail "the existing tree's submodule was rewritten"
    run git -C "$tmp/main" rev-parse --verify --quiet test/shared-name
    [ "$status" -ne 0 ] || fail "the colliding branch was created anyway"
    [ "$(git -C "$wt" rev-parse --abbrev-ref HEAD)" = "fix/shared-name" ]
    rm -rf "$tmp"
}

@test "re-running for the same branch without --setup-only is refused untouched" {
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build feat/again
    [ "$status" -eq 0 ] || fail "first setup failed: $output"
    wt="$tmp/main/.worktrees/again"
    mark_tree "$wt"

    run bash "$tmp/main/scripts/setup-worktree.sh" --no-build feat/again
    [ "$status" -eq 1 ] || fail "an existing worktree was set up again: $output"
    [[ "$output" == *"--setup-only"* ]] || fail "no way forward offered: $output"
    grep -q "wip" "$wt/lib/lvgl/src/lv_thing.c" || fail "the existing tree's submodule was rewritten"
    rm -rf "$tmp"
}

@test "--setup-only of a different branch's worktree is refused" {
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build fix/shared-name
    [ "$status" -eq 0 ] || fail "first setup failed: $output"
    run bash "$tmp/main/scripts/setup-worktree.sh" --setup-only --no-build test/shared-name
    [ "$status" -eq 1 ] || fail "set up a tree holding another branch: $output"
    rm -rf "$tmp"
}

@test "a live claim by another session refuses even a same-branch --setup-only" {
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf" HELIX_CLAIM_DIR="$tmp/claims"
    build_fixture_repo "$tmp"
    cp scripts/helix-claim "$tmp/main/scripts/"
    run bash "$tmp/main/scripts/setup-worktree.sh" --base HEAD --no-build feat/held
    [ "$status" -eq 0 ] || fail "first setup failed: $output"
    wt="$tmp/main/.worktrees/held"
    mark_tree "$wt"

    sleep 60 &
    holder=$!
    (cd "$tmp/main" && scripts/helix-claim take worktree:held impl --pid "$holder") >/dev/null
    run bash "$tmp/main/scripts/setup-worktree.sh" --setup-only --no-build feat/held
    kill "$holder"
    [ "$status" -eq 1 ] || fail "set up a tree another session holds: $output"
    [[ "$output" == *"another session holds"* ]] || fail "no reason given: $output"
    grep -q "wip" "$wt/lib/lvgl/src/lv_thing.c" || fail "the held tree's submodule was rewritten"
    rm -rf "$tmp"
}

# --- build stamps that decide whether the cloned objects survive ---------------
#
# Each of these is either compared by content at parse time (and rewritten `now`
# on a mismatch) or is a prerequisite of build/.patches-applied, which every
# object reaches. A fresh one on any of them rebuilds the whole cloned tree, and
# a stale .build-target makes the first make run `make clean`.

# --- seeding build/obj ----------------------------------------------------------
#
# make links every object it finds. An object whose source this branch does not
# have (or a source it adds) has no fresh mtime to force a rebuild, so it would
# be linked into a binary that matches neither branch.

@test "build/obj is not cloned when the base's source set differs from the main tree's" {
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    main="$tmp/main"
    git -C "$main" branch rel
    mkdir -p "$main/src" "$main/build/obj"
    echo 'int only_on_main;' > "$main/src/only_on_main.c"
    git -C "$main" add src/only_on_main.c
    git -C "$main" commit -qm "main-only source"
    : > "$main/build/obj/only_on_main.o"

    run bash "$main/scripts/setup-worktree.sh" --base rel --no-build feat/stale
    [ "$status" -eq 0 ] || fail "setup failed: $output"
    [ ! -e "$main/.worktrees/stale/build/obj/only_on_main.o" ] \
        || fail "main's object was seeded into a branch without its source"
    rm -rf "$tmp"
}

@test "build/obj is not cloned when a lib/ submodule is pinned at another revision" {
    tmp="$(mktemp -d)"
    export CCACHE_CONFIGPATH="$tmp/ccache.conf"
    build_fixture_repo "$tmp"
    main="$tmp/main"
    printf 'reapply-patches:\n\t@true\n' > "$main/Makefile"
    git -C "$main" add Makefile
    git -C "$main" commit -qm stub
    git -C "$main" branch rel
    git -C "$main/lib/lvgl" -c user.name=t -c user.email=t@t commit -q --allow-empty -m bump
    git -C "$main" commit -qam "bump lvgl pin"
    mkdir -p "$main/build/obj"
    : > "$main/build/obj/lvgl_obj.o"

    run bash "$main/scripts/setup-worktree.sh" --base rel --no-build feat/pin
    [ "$status" -eq 0 ] || fail "setup failed: $output"
    [ ! -e "$main/.worktrees/pin/build/obj/lvgl_obj.o" ] \
        || fail "objects built against another lvgl revision were seeded"
    rm -rf "$tmp"
}

