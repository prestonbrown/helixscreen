#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Regression tests for `make reset-patches` covering BOTH submodules.

load helpers

setup() {
    REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
    PATCHES_MK="$REPO_ROOT/mk/patches.mk"

    # The reset loop for each submodule is emitted as one shell line, told apart by
    # the submodule path inside it.
    DRYRUN="$(scratch_make -n reset-patches 2>/dev/null)"
}

# The list as mk/patches.mk declares it, so the tests follow the variable rather
# than a copy of it that can drift.
declared_files() { # <variable>
    sed -n "/^$1[[:space:]]*:=/,/^\$/p" "$PATCHES_MK" | sed "s/^$1[[:space:]]*:=//" |
        tr -d '\\' | tr ' \t' '\n' | grep -v '^#' | grep -v '^$'
}

@test "every declared libhv and lua patched file is in its reset loop" {
    local row var dir loop files f
    for row in "LIBHV_PATCHED_FILES|lib/libhv" "LUA_PATCHED_FILES|lib/lua"; do
        IFS='|' read -r var dir <<< "$row"
        loop="$(printf '%s\n' "$DRYRUN" | grep 'for file in' | grep "$dir" || true)"
        files="$(declared_files "$var")"
        [ -n "$loop" ] && [ -n "$files" ] || { echo "row $row: no loop or no list"; return 1; }
        for f in $files; do
            grep -qF -- "$f" <<<"$loop" || { echo "row $row: not reset: $f"; return 1; }
        done
    done
}

@test "reapply-patches resets before re-applying" {
    local dryrun reset_at apply_at
    dryrun="$(scratch_make -n reapply-patches 2>/dev/null)"

    # Reset half: the libhv restore loop.
    reset_at="$(printf '%s\n' "$dryrun" | grep -n 'for file in' | grep 'lib/libhv' |
        head -1 | cut -d: -f1)"
    # Apply half: dropping the stamp is precisely what makes this a FORCED
    # apply rather than the no-op that a current stamp would produce.
    apply_at="$(printf '%s\n' "$dryrun" | grep -n 'rm -f build/\.patches-applied' |
        head -1 | cut -d: -f1)"

    [ -n "$reset_at" ]
    [ -n "$apply_at" ]
    [ "$reset_at" -lt "$apply_at" ]
}

# The paths a patch touches, created files included (`+++ b/` lines).
patch_paths() { sed -n 's|^+++ b/||p' "$1" | sort -u; }

@test "every file a patch touches is declared in its submodule's patched-files list" {
    local p var f missing=""
    for p in "$REPO_ROOT"/patches/*.patch; do
        case "$(basename "$p")" in
            lvgl*) var=LVGL_PATCHED_FILES ;;
            libhv*) var=LIBHV_PATCHED_FILES ;;
            lua*) var=LUA_PATCHED_FILES ;;
            *) continue ;;
        esac
        declared=$(declared_files "$var")
        while IFS= read -r f; do
            printf '%s\n' "$declared" | grep -qxF -- "$f" || missing="$missing $(basename "$p"):$f"
        done < <(patch_paths "$p")
    done
    [ -z "$missing" ] || fail "not in a *_PATCHED_FILES list, so a reset leaves it patched:$missing"
}

switched_fixture() {
    FIX="$BATS_TEST_TMPDIR/super"
    SUB="$FIX/lib/fake"
    mkdir -p "$FIX/patches" "$FIX/mk" "$SUB"
    git -C "$SUB" init -q
    git -C "$SUB" config user.email t@example.invalid
    git -C "$SUB" config user.name Fixture
    printf 'one\n' >"$SUB/one.txt"
    printf 'two\n' >"$SUB/two.txt"
    git -C "$SUB" add one.txt two.txt
    git -C "$SUB" commit -qm pristine

    printf 'one\nALPHA\n' >"$SUB/one.txt"
    git -C "$SUB" diff -- one.txt >"$FIX/patches/alpha.patch"
    git -C "$SUB" checkout -q -- one.txt
    printf 'three\n' >"$SUB/three.txt"
    git -C "$SUB" add -N three.txt
    git -C "$SUB" diff -- three.txt >"$FIX/patches/gamma.patch"
    git -C "$SUB" reset -q -- three.txt
    rm -f "$SUB/three.txt"

    printf 'FAKE_DIR := lib/fake\n' >"$FIX/Makefile"
    printf '\t$(APPLY_PATCH) $(FAKE_DIR) $(PATCH_DIR)/%s.patch "x"\n' alpha gamma >"$FIX/mk/patches.mk"
    git -C "$SUB" apply "$FIX/patches/alpha.patch"
    git -C "$SUB" apply "$FIX/patches/gamma.patch"
    python3 "$REPO_ROOT/scripts/check_patch_drift.py" --repo-root "$FIX" --write-stamp >/dev/null
}

run_switched_reset() {
    local none="$BATS_TEST_TMPDIR/none"
    run run_mk_fragment "$PATCHES_MK" '^CHECK_PATCH_DRIFT :=' reset-patches \
        CHECK_PATCH_DRIFT="python3 $REPO_ROOT/scripts/check_patch_drift.py --repo-root $FIX" \
        OWN_GIT_DIR="bash $REPO_ROOT/scripts/own_git_dir.sh" \
        LVGL_DIR="$SUB" LVGL_PATCHED_FILES=two.txt \
        LIBHV_DIR="$none" LIBHV_PATCHED_FILES= LUA_DIR="$none" LUA_PATCHED_FILES=
}

@test "reset-patches undoes the applied patch set after the superproject moves to another" {
    switched_fixture
    [ -n "$(git -C "$SUB" status --porcelain)" ]
    [ -f "$SUB/three.txt" ]
    run_switched_reset
    [ "$status" -eq 0 ] || fail "reset failed: $output"
    [ ! -e "$SUB/three.txt" ] || fail "patch-created three.txt left behind"
    [ -z "$(git -C "$SUB" status --porcelain)" ] || fail "not pristine: $(git -C "$SUB" status --porcelain)"
}

@test "reset-patches deletes only the untracked files the stamp names" {
    switched_fixture
    printf 'mine\n' >"$SUB/other.txt"
    run_switched_reset
    [ "$status" -eq 0 ] || fail "reset failed: $output"
    [ -f "$SUB/other.txt" ]
    [ ! -e "$SUB/three.txt" ]
}

untarred_fixture() {
    switched_fixture
    rm -rf "$SUB/.git"
    git -C "$FIX" init -q
}

@test "reset-patches leaves a submodule with no .git alone" {
    # git would answer from the superproject, where these files are untracked,
    # and the recipe would delete the upstream file it cannot restore.
    untarred_fixture
    run run_mk_fragment "$PATCHES_MK" '^CHECK_PATCH_DRIFT :=' reset-patches \
        CHECK_PATCH_DRIFT="python3 $REPO_ROOT/scripts/check_patch_drift.py --repo-root $FIX" \
        OWN_GIT_DIR="bash $REPO_ROOT/scripts/own_git_dir.sh" \
        LVGL_DIR="$SUB" LVGL_PATCHED_FILES="one.txt two.txt" \
        LIBHV_DIR="$BATS_TEST_TMPDIR/none" LIBHV_PATCHED_FILES= \
        LUA_DIR="$BATS_TEST_TMPDIR/none" LUA_PATCHED_FILES=
    [ "$status" -eq 0 ] || fail "reset failed: $output"
    grep -q 'not a git checkout' <<<"$output" || fail "no skip notice: $output"
    [ -f "$SUB/one.txt" ] || fail "upstream one.txt deleted"
    [ -f "$SUB/two.txt" ] || fail "upstream two.txt deleted"
    grep -q '^ALPHA$' "$SUB/one.txt"
}

@test "the patch stamp is never filed in an enclosing repository's git dir" {
    untarred_fixture
    run python3 "$REPO_ROOT/scripts/check_patch_drift.py" --repo-root "$FIX" --write-stamp
    [ "$status" -eq 0 ] || fail "write-stamp failed: $output"
    [ ! -e "$FIX/.git/helix-patches-applied.json" ] || fail "stamp filed in the superproject's git dir"
    run python3 "$REPO_ROOT/scripts/check_patch_drift.py" --repo-root "$FIX"
    [ "$status" -eq 0 ] || fail "drift check failed: $output"
    grep -q 'not a git checkout' <<<"$output"
}
