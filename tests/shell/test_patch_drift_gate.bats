#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

load helpers

GATE="scripts/check_patch_drift.py"

# Build a miniature repo shaped like this one: a Makefile that names a submodule
# directory, an mk/patches.mk whose apply lines bind patches to it, a patches/
# directory, and the submodule itself as a real git repo.
setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1

    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    SUB="$ROOT/lib/fake"
    mkdir -p "$ROOT/patches" "$ROOT/mk" "$SUB"

    git -C "$SUB" init -q
    git -C "$SUB" config user.email t@example.invalid
    git -C "$SUB" config user.name "Fixture"
    printf 'one\n' > "$SUB/one.txt"
    printf 'two\n' > "$SUB/two.txt"
    git -C "$SUB" add one.txt two.txt
    git -C "$SUB" commit -qm pristine

    # alpha.patch / beta.patch modify a tracked file each; gamma.patch CREATES
    # one, which is the case a plain `git diff` dirty check cannot see.
    printf 'one\nALPHA\n' > "$SUB/one.txt"
    git -C "$SUB" diff -- one.txt > "$ROOT/patches/alpha.patch"
    git -C "$SUB" checkout -- one.txt

    printf 'two\nBETA\n' > "$SUB/two.txt"
    git -C "$SUB" diff -- two.txt > "$ROOT/patches/beta.patch"
    git -C "$SUB" checkout -- two.txt

    printf 'three\n' > "$SUB/three.txt"
    git -C "$SUB" add -N three.txt
    git -C "$SUB" diff -- three.txt > "$ROOT/patches/gamma.patch"
    git -C "$SUB" reset -q -- three.txt
    rm -f "$SUB/three.txt"

    # An exempt patch: on the shelf, deliberately applied by nothing.
    printf 'exempt, applied by nothing\n' > "$ROOT/patches/zeta.patch"

    cat > "$ROOT/Makefile" <<'MAKE_EOF'
FAKE_DIR := lib/fake
MAKE_EOF

    write_patches_mk alpha beta gamma
}

# Regenerate mk/patches.mk with an apply line per named patch, in the exact
# shape the real one uses.
write_patches_mk() {
    {
        echo 'PATCH_EXEMPT := zeta.patch'
        echo 'PATCH_DIR := $(abspath patches)'
        for name in "$@"; do
            printf '\t$(Q)if git -C $(FAKE_DIR) apply --check $(PATCH_DIR)/%s.patch 2>/dev/null; then \\\n' "$name"
            printf '\t\tgit -C $(FAKE_DIR) apply $(PATCH_DIR)/%s.patch; \\\n' "$name"
            printf '\tfi\n'
        done
    } > "$ROOT/mk/patches.mk"
}

apply_all() {
    git -C "$SUB" apply "$ROOT/patches/alpha.patch"
    git -C "$SUB" apply "$ROOT/patches/beta.patch"
    git -C "$SUB" apply "$ROOT/patches/gamma.patch"
}

write_stamp() {
    run python3 "$GATE" --repo-root "$ROOT" --write-stamp
    [ "$status" -eq 0 ]
}

run_gate() {
    run python3 "$GATE" --repo-root "$ROOT" "$@"
}

# Put the fixture in the normal steady state: patches applied, stamp written.
in_sync() {
    apply_all
    write_stamp
}

@test "a fresh clone, and applied-and-stamped patches, are not drift" {
    run_gate
    [ "$status" -eq 0 ]
    contains "no patch drift" "$output"
    in_sync
    run_gate
    [ "$status" -eq 0 ]
    contains "no patch drift" "$output"
}

@test "an edited, added, removed, unstamped or hand-changed patch state is drift" {
    local row says
    cp -a "$ROOT" "$ROOT.pristine"
    while IFS='|' read -r row says; do
        rm -rf "$ROOT"
        cp -a "$ROOT.pristine" "$ROOT"
        case $row in
            edited) in_sync; edit_an_applied_patch ;;
            added) in_sync
                printf 'one\nALPHA\nDELTA\n' > "$SUB/one.txt"
                git -C "$SUB" diff -- one.txt > "$ROOT/patches/delta.patch"
                git -C "$SUB" checkout -- one.txt
                git -C "$SUB" apply "$ROOT/patches/alpha.patch"
                write_patches_mk alpha beta gamma delta ;;
            file-changed) in_sync; printf 'one\nALPHA\nhand edit\n' > "$SUB/one.txt" ;;
            no-stamp) apply_all ;;
            removed) in_sync; rm -f "$ROOT/patches/beta.patch"; write_patches_mk alpha gamma ;;
        esac
        run_gate
        [ "$status" -eq 1 ] || fail "row: $row: status $status: $output"
        contains "$says" "$output"
    done <<'ROWS'
edited|edited since
added|never applied
file-changed|changed since
no-stamp|make reapply-patches
removed|gone from patches/
ROWS
}

init_root_repo() {
    # The stale-stamp discrimination needs a superproject git can ask about:
    # commit the fixture's shelf and wiring so a deleted patch is either
    # ref-held (a real removal) or ref-less (never shipped anywhere).
    git -C "$ROOT" init -q
    git -C "$ROOT" config user.email t@example.invalid
    git -C "$ROOT" config user.name "Fixture"
    printf 'FAKE_DIR := lib/fake\n' > "$ROOT/Makefile"
    git -C "$ROOT" add Makefile mk/patches.mk patches
    git -C "$ROOT" commit -qm fixture
}

@test "--pre-apply allows a brand new patch through" {
    # A new patch's guard tests a marker that is not in the tree, so the apply
    # blocks about to run WILL apply it. An edited patch's guard tests a marker
    # the old revision already left behind, which is why that one still fails.
    in_sync
    printf 'one\nALPHA\nDELTA\n' > "$SUB/one.txt"
    git -C "$SUB" diff -- one.txt > "$ROOT/patches/delta.patch"
    git -C "$SUB" checkout -- one.txt
    git -C "$SUB" apply "$ROOT/patches/alpha.patch"
    write_patches_mk alpha beta gamma delta

    run_gate --pre-apply
    [ "$status" -eq 0 ]

    # ...and the ungated mode still calls it out.
    run_gate
    [ "$status" -eq 1 ]
}

# A pre-commit hook exports GIT_DIR/GIT_WORK_TREE pointing at the superproject.
@test "a hook's leaked GIT_DIR does not fake a missing stamp" {
    in_sync
    run env GIT_DIR="$ROOT/.git" GIT_WORK_TREE="$ROOT" \
        python3 "$GATE" --repo-root "$ROOT"
    [ "$status" -eq 0 ]
    [[ "$output" != *"no-stamp"* ]]
}

@test "the per-worktree patch stamp depends on the shared applied-stamp" {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    local problems=""

    grep -qE '^\$\(PATCHES_STAMP\):.*\$\(APPLIED_STAMP_ID\)' mk/patches.mk \
        || problems="the stamp rule does not list \$(APPLIED_STAMP_ID); "
    # The id is only a proxy: it has to be hashed FROM the applied-stamps, or it
    # never moves when another worktree re-patches.
    grep -qE '^APPLIED_STAMP_HASH_CMD = cat .*\$\(APPLIED_STAMPS\)' mk/patches.mk \
        || problems="${problems}the id is not derived from \$(APPLIED_STAMPS); "
    grep -qE '^APPLIED_STAMP_HASH := \$\(shell \$\(APPLIED_STAMP_HASH_CMD\)\)' mk/patches.mk \
        || problems="${problems}the id is not the hash of that command; "

    local db
    db="$(make_db | grep '^APPLIED_STAMPS := ')"
    # Anchored: a path that merely starts with the name is a different file,
    # and make would be watching something the gate never writes.
    grep -qE 'modules/lvgl/helix-patches-applied\.json( |$)' <<<"$db" \
        || problems="${problems}no lvgl applied-stamp in the make database; "
    grep -qE 'modules/libhv/helix-patches-applied\.json( |$)' <<<"$db" \
        || problems="${problems}no libhv applied-stamp in the make database; "
    grep -qE 'modules/lib/lua/helix-patches-applied\.json( |$)' <<<"$db" \
        || problems="${problems}no lua applied-stamp in the make database"

    [ -z "$problems" ] || { echo "$problems"; false; }
}

# Move the fixture submodule outside the repo and leave a symlink behind: the
# shape of a worktree whose lib/ entry points into another tree's checkout.
share_sub_from_another_tree() {
    SHARED_SUB="${BATS_TEST_TMPDIR:-$(mktemp -d)}/other-tree/lib/fake"
    mkdir -p "$(dirname "$SHARED_SUB")"
    mv "$SUB" "$SHARED_SUB"
    ln -s "$SHARED_SUB" "$SUB"
}

# The drift used by both cases below: an applied patch grows a hunk the
# submodule does not carry.
edit_an_applied_patch() {
    printf 'one\nALPHA\nALPHA_NEW\n' > "$SUB/one.txt"
    git -C "$SUB" diff -- one.txt > "$ROOT/patches/alpha.patch"
    printf 'one\nALPHA\n' > "$SUB/one.txt"
}

@test "drift in a symlinked submodule does not tell you to reapply" {
    in_sync
    share_sub_from_another_tree
    edit_an_applied_patch

    run_gate
    [ "$status" -eq 1 ]
    contains "Do NOT run" "$output"
    # Naming the real target is the point: it is the tree that would be damaged.
    contains "$SHARED_SUB" "$output"
    contains "setup-worktree.sh --setup-only" "$output"
    case "$output" in
        *"Fix: make reapply-patches"*)
            printf 'symlinked tree was told to reapply:\n%s\n' "$output" >&2
            return 1
            ;;
    esac
}

commit_root() {
    git -C "$ROOT" add Makefile mk/patches.mk patches
    git -C "$ROOT" commit -qm "$1"
}

# delta.patch on the shelf and wired, committed; nothing applies it.
commit_new_delta_patch() {
    printf 'one\nALPHA\nDELTA\n' > "$SUB/one.txt"
    git -C "$SUB" diff -- one.txt > "$ROOT/patches/delta.patch"
    printf 'one\nALPHA\n' > "$SUB/one.txt"
    write_patches_mk alpha beta gamma delta
    commit_root "add delta"
}

# alpha.patch grows a hunk the applied submodule does not carry, committed.
commit_edited_alpha_patch() {
    printf 'one\nALPHA\nALPHA_NEW\n' > "$SUB/one.txt"
    git -C "$SUB" diff -- one.txt > "$ROOT/patches/alpha.patch"
    printf 'one\nALPHA\n' > "$SUB/one.txt"
    commit_root "edit alpha"
}

@test "--pending-since: only drift the pushed commits explain is a note" {
    local row
    init_root_repo
    in_sync
    cp -a "$ROOT" "$ROOT.pristine"
    for row in new-patch dirty-edit outside-range file-changed; do
        rm -rf "$ROOT"
        cp -a "$ROOT.pristine" "$ROOT"
        base=$(git -C "$ROOT" rev-parse HEAD)
        case $row in
            new-patch) commit_new_delta_patch ;;
            dirty-edit) commit_edited_alpha_patch; printf '# in flight\n' >> "$ROOT/patches/alpha.patch" ;;
            outside-range)
                commit_edited_alpha_patch
                base=$(git -C "$ROOT" rev-parse HEAD)
                printf '# unrelated\n' >> "$ROOT/Makefile"
                commit_root "unrelated" ;;
            file-changed) commit_new_delta_patch; printf 'two\nBETA\nhand edit\n' > "$SUB/two.txt" ;;
        esac
        run_gate --pending-since "$base"
        case $row in
            new-patch)
                [ "$status" -eq 0 ] || fail "row: $row: $output"
                contains "[patch-unapplied] lib/fake delta.patch" "$output"
                lacks "❌" "$output" ;;
            file-changed)
                [ "$status" -eq 1 ] || fail "row: $row: $output"
                contains "[file-changed] lib/fake two.txt" "$output" ;;
            *)
                [ "$status" -eq 1 ] || fail "row: $row: $output"
                contains "[patch-edited] lib/fake alpha.patch" "$output"
                lacks "pushed commits explain" "$output" ;;
        esac
    done
}

setup_hook_fixture() {
    init_root_repo
    mkdir -p "$ROOT/scripts"
    cp "$GATE" "$ROOT/scripts/check_patch_drift.py"
    cp "$(dirname "$GATE")/own_git_dir.sh" "$ROOT/scripts/own_git_dir.sh"
    printf '#!/bin/sh\necho "qc-sweep skip-drift=${HELIX_QC_SKIP_PATCH_DRIFT:-unset}"\n' \
        > "$ROOT/scripts/quality-checks.sh"
    chmod +x "$ROOT/scripts/quality-checks.sh"
    # The hook links each lib/ submodule into its throwaway checkout, which
    # needs lib/ to be a tracked directory there, as it is in the real repo.
    touch "$ROOT/lib/.keep"
    git -C "$ROOT" add scripts lib/.keep
    git -C "$ROOT" commit -qm scripts
}

HOOK="$BATS_TEST_DIRNAME/../../.githooks/pre-push"

run_hook() {
    local target remote="$1"
    target=$(git -C "$ROOT" rev-parse HEAD)
    run env -u GIT_DIR -u GIT_WORK_TREE -u GIT_INDEX_FILE -u GIT_OBJECT_DIRECTORY \
        bash -c 'cd "$1" && printf "refs/heads/main %s refs/heads/main %s\n" "$2" "$3" | bash "$4"' \
        _ "$ROOT" "$target" "$remote" "$HOOK"
}

@test "pre-push fast path: a pushed new patch is a note and the push proceeds" {
    setup_hook_fixture
    in_sync
    base=$(git -C "$ROOT" rev-parse HEAD)
    commit_new_delta_patch

    run_hook "$base"
    [ "$status" -eq 0 ]
    contains "full quality sweep" "$output"
    contains "qc-sweep skip-drift=1" "$output"
    contains "[patch-unapplied] lib/fake delta.patch" "$output"
    lacks "YOUR WORKING TREE" "$output"
}

@test "pre-push isolated path: a changed submodule file still rejects the push" {
    setup_hook_fixture
    in_sync
    base=$(git -C "$ROOT" rev-parse HEAD)
    commit_new_delta_patch
    printf 'two\nBETA\nhand edit\n' > "$SUB/two.txt"
    printf '# in flight\n' >> "$ROOT/Makefile"

    run_hook "$base"
    [ "$status" -eq 1 ]
    contains "[file-changed] lib/fake two.txt" "$output"
    contains "YOUR WORKING TREE" "$output"
}

PUSH_RANGE_LIB="$BATS_TEST_DIRNAME/../../.githooks/lib/push-range.sh"

# main and release/1.0 fork at m0; feat is cut from release/1.0.
setup_fork_fixture() {
    P="$BATS_TEST_TMPDIR/forks"
    git init -q -b main "$P"
    git -C "$P" config user.email t@example.invalid
    git -C "$P" config user.name Fixture
    git -C "$P" commit -q --allow-empty -m m0
    M0=$(git -C "$P" rev-parse HEAD)
    git -C "$P" checkout -q -b release/1.0
    git -C "$P" commit -q --allow-empty -m r1
    R1=$(git -C "$P" rev-parse HEAD)
    git -C "$P" checkout -q main
    git -C "$P" commit -q --allow-empty -m m1
    git -C "$P" update-ref refs/remotes/origin/main main
    git -C "$P" checkout -q -b feat release/1.0
    git -C "$P" commit -q --allow-empty -m f1
    F1=$(git -C "$P" rev-parse HEAD)
}

run_push_base() { # <remote sha> <target>
    run env -u GIT_DIR -u GIT_WORK_TREE -u GIT_INDEX_FILE \
        bash -c 'cd "$1" && . "$2" && push_base "$3" "$4"' _ "$P" "$PUSH_RANGE_LIB" "$1" "$2"
}

@test "push_base measures a new branch from its nearest fork, not from main" {
    setup_fork_fixture
    mkdir -p "$P/scripts"
    cp scripts/diff_base.py "$P/scripts/"
    run_push_base 0000000000000000000000000000000000000000 "$F1"
    [ "$status" -eq 0 ]
    [ "$output" = "$R1" ]
}
