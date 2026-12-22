#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/apply_submodule_patch.sh - the single apply verdict
# shared by every stanza in mk/patches.mk.
#
# The verdict must be three-way and honest: a patch either applies, is
# recognized as already applied by a reverse check, or is refused. An
# else-branch that prints "already applied" whenever `git apply --check`
# fails turns a dead patch into a green line, because the same non-zero exit
# covers "already applied" and "will never apply again". Only a from-clean
# run (HELIX_PATCHES_FROM_CLEAN=1, set by `make reapply-patches`) can judge
# the third case: there nothing is applied yet, so every patch must take its
# apply branch. Incremental runs warn instead of failing, because a sibling
# patch earlier in the same recipe may legitimately have moved the context a
# shared-file patch needs.
#
# The flag is a claim about the tree, and the claim is verified, not assumed:
# on a non-pristine checkout a healthy shared-file patch reads "neither" too,
# so there the fatal downgrades to the warn branch.

load helpers

HELPER="scripts/apply_submodule_patch.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1

    # make exports HELIX_FROM_CLEAN_SENTINEL into its recipe shells, and bats
    # runs inside one, so the real tree's build/.patches-from-clean would
    # otherwise leak into these fixture verdicts. A test that exercises the
    # sentinel sets its own explicitly.
    unset HELIX_FROM_CLEAN_SENTINEL
    # CI exports the from-clean flag at the workflow level, reaching bats the
    # same way: without this unset, every warn-branch test below would take the
    # fatal branch there. Tests that want the flag set pass it per run.
    unset HELIX_PATCHES_FROM_CLEAN

    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    SUB="$ROOT/lib/fake"
    mkdir -p "$ROOT/patches" "$SUB"

    git -C "$SUB" init -q
    git -C "$SUB" config user.email t@example.invalid
    git -C "$SUB" config user.name "Fixture"
    printf 'one\n' > "$SUB/one.txt"
    git -C "$SUB" add one.txt
    git -C "$SUB" commit -qm pristine

    # good.patch matches the pristine file.
    printf 'one\nALPHA\n' > "$SUB/one.txt"
    git -C "$SUB" diff -- one.txt > "$ROOT/patches/good.patch"
    git -C "$SUB" checkout -- one.txt

    # dead.patch matches no state the submodule can ever reach: neither a
    # forward nor a reverse check can pass.
    cat > "$ROOT/patches/dead.patch" <<'EOF'
diff --git a/one.txt b/one.txt
--- a/one.txt
+++ b/one.txt
@@ -1 +1 @@
-drifted-base
+drifted-new
EOF
}

@test "a matching patch applies from clean, and the next run finds it already applied" {
    HELIX_PATCHES_FROM_CLEAN=1 run "$HELPER" "$SUB" "$ROOT/patches/good.patch" "fixture patch"
    [ "$status" -eq 0 ]
    grep -q 'fixture patch applied' <<<"$output"
    run "$HELPER" "$SUB" "$ROOT/patches/good.patch" "fixture patch"
    [ "$status" -eq 0 ]
    grep -q 'fixture patch already applied' <<<"$output"
    # The reverse-apply branch leaves the tree alone.
    [ "$(grep -c '^ALPHA$' "$SUB/one.txt")" -eq 1 ]
}

@test "a dead patch warns on an incremental run and fails a from-clean run" {
    run "$HELPER" "$SUB" "$ROOT/patches/dead.patch" "fixture patch"
    [ "$status" -eq 0 ]
    grep -q 'not verifiable in place' <<<"$output"
    # A green glyph on the warning is how a dead patch hides.
    lacks '✓' "$output"

    HELIX_PATCHES_FROM_CLEAN=1 run "$HELPER" "$SUB" "$ROOT/patches/dead.patch" "fixture patch"
    [ "$status" -eq 1 ]
    grep -q 'does not apply to a clean checkout' <<<"$output"
    grep -q 'Regenerate it' <<<"$output"
    # The other way out: a patch every file of which a later patch owns is deleted.
    grep -q 'superseded' <<<"$output"
}

@test "a hostile git environment cannot bend the verdict" {
    # A pre-commit hook exports GIT_DIR/GIT_WORK_TREE/GIT_INDEX_FILE for the
    # superproject; if those leak into the helper's git calls, every question
    # about the submodule is answered by the wrong repository. The decoy is
    # kept dirty so the from-clean check would read "not pristine" from it
    # and wrongly holster the fatal on a pristine submodule.
    git init -q "$ROOT/decoy"
    printf 'decoy\n' > "$ROOT/decoy/one.txt"
    git -C "$ROOT/decoy" add one.txt
    git -C "$ROOT/decoy" -c user.email=t@example.invalid -c user.name=Fixture commit -qm decoy
    printf 'dirty\n' > "$ROOT/decoy/one.txt"

    GIT_DIR="$ROOT/decoy/.git" GIT_WORK_TREE="$ROOT/decoy" \
        GIT_INDEX_FILE="$ROOT/decoy/.git/index" HELIX_PATCHES_FROM_CLEAN=1 \
        run "$HELPER" "$SUB" "$ROOT/patches/dead.patch" "fixture patch"
    [ "$status" -eq 1 ]
    grep -q 'does not apply to a clean checkout' <<<"$output"

    GIT_DIR="$ROOT/decoy/.git" GIT_WORK_TREE="$ROOT/decoy" \
        GIT_INDEX_FILE="$ROOT/decoy/.git/index" HELIX_PATCHES_FROM_CLEAN=1 \
        run "$HELPER" "$SUB" "$ROOT/patches/good.patch" "fixture patch"
    [ "$status" -eq 0 ]
    grep -q 'fixture patch applied' <<<"$output"
    # The patch landed in the submodule; the decoy's dirty file is untouched.
    grep -q '^ALPHA$' "$SUB/one.txt"
    [ "$(cat "$ROOT/decoy/one.txt")" = "dirty" ]
}

@test "reapply-patches judges from clean" {
    # The from-clean verdict only binds when the flag actually reaches the
    # recipe shells: the sub-make must pass it and the variable must be
    # exported.
    grep -q 'force-apply-patches HELIX_PATCHES_FROM_CLEAN=1' mk/patches.mk
    grep -q '^export HELIX_PATCHES_FROM_CLEAN' mk/patches.mk
}

# A source tarball unpacks the submodules as plain directories, and git then
# answers from whatever encloses them.
#   dangling:     Buildroot's git download keeps the .git gitfile but not the
#                 .git/modules it points at, and git refuses to run there.
#   superproject: every path in the patch is outside the submodule directory, so
#                 `git apply` skips them all and exits 0 over an untouched file.
@test "a submodule unpacked without its repository is patched once" {
    local tree helper="$PWD/$HELPER"
    cd "$ROOT" || return 1
    rm -rf "$SUB/.git"
    for tree in dangling superproject; do
        printf 'one\n' > "$SUB/one.txt"
        rm -f "$SUB/.git"
        if [ "$tree" = dangling ]; then
            printf 'gitdir: ../../.git/modules/fake\n' > "$SUB/.git"
        else
            git init -q "$ROOT"
        fi
        run "$helper" lib/fake patches/good.patch "fixture patch"
        [ "$status" -eq 0 ] && grep -q 'fixture patch applied' <<<"$output" \
            || { echo "row: $tree first run: $output"; return 1; }
        run "$helper" lib/fake patches/good.patch "fixture patch"
        [ "$status" -eq 0 ] && grep -q 'fixture patch already applied' <<<"$output" \
            || { echo "row: $tree second run: $output"; return 1; }
        [ "$(grep -c '^ALPHA$' "$SUB/one.txt")" -eq 1 ] || { echo "row: $tree not patched once"; return 1; }
    done
}
