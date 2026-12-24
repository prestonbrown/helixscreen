#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Guardrail for the in-app self-update platform picker.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
CROSS_MK="$WORKTREE_ROOT/mk/cross.mk"
PLATFORM_TABLE_CPP="$WORKTREE_ROOT/src/platform/platform_table.cpp"
RELEASE_YML="$WORKTREE_ROOT/.github/workflows/release.yml"
PLATFORM_SH="$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
CRASH_WORKER_TS="$WORKTREE_ROOT/server/crash-worker/src/index.ts"

load helpers

_release_matrix_platforms() {
    release_matrix_platforms "$RELEASE_YML"
}

# The quoted return values of current_key()'s body.
_current_keys() {
    awk '/std::string current_key\(\)/,/^}/' "$PLATFORM_TABLE_CPP" |
        grep -oE 'return "[a-z0-9_-]+"' | grep -oE '"[a-z0-9_-]+"' | tr -d '"' | sort -u
}

@test "every HELIX_PLATFORM_* in cross.mk has a branch in current_key()" {
    # Extract the -DHELIX_PLATFORM_X tokens from mk/cross.mk. The set is
    # authoritative: every platform we build for is tagged with one of these.
    local platforms
    platforms=$(grep -oE -- '-DHELIX_PLATFORM_[A-Z0-9_]+' "$CROSS_MK" \
                | sed 's/^-D//' | sort -u)

    [ -n "$platforms" ]  # sanity: we expect at least one

    local missing=""
    for p in $platforms; do
        # Accept either `#ifdef HELIX_PLATFORM_X` or `defined(HELIX_PLATFORM_X)`.
        if ! grep -qE "(ifdef $p\b|defined\($p\))" "$PLATFORM_TABLE_CPP"; then
            missing="$missing $p"
        fi
    done

    if [ -n "$missing" ]; then
        echo "The following HELIX_PLATFORM_* macros are built by mk/cross.mk"
        echo "but have no branch in helix::platform::current_key():"
        echo "   $missing"
        echo ""
        echo "Add matching '#elif defined(...)' branches returning the correct"
        echo "asset key, OR the device will silently fall through to 'pi' on"
        echo "self-update and download the wrong release tarball."
        false
    fi
}

@test "each release platform and each current_key() value has a platform table row" {
    local matrix returns p missing=""
    matrix=$(_release_matrix_platforms)
    returns=$(_current_keys)
    [ -n "$matrix" ]
    [ -n "$returns" ]

    for p in $matrix $returns; do
        grep -qE "^    \{\"$p\"," "$PLATFORM_TABLE_CPP" || missing="$missing $p"
    done
    [ -z "$missing" ] || { echo "no kPlatforms row:$missing"; false; }
}

@test "crash worker KNOWN_PLATFORMS covers current_key() plus declared retired keys" {
    local returns
    returns=$(_current_keys)
    [ -n "$returns" ]

    local worker
    worker=$(awk '/const KNOWN_PLATFORMS = new Set\(\[/,/\]\);/' \
             "$CRASH_WORKER_TS" | grep -oE '"[a-z0-9_-]+"' | tr -d '"' | sort -u)

    # An empty extraction means the literal was reformatted and this gate is
    # reading nothing -- fail rather than silently pass over no corpus.
    [ -n "$worker" ]

    local retired="k1 ad5x cc1"

    local missing=""
    for r in $returns; do
        echo "$worker" | grep -qx "$r" || missing="$missing $r"
    done

    local undeclared="" unjustified="" dropped=""
    for w in $worker; do
        echo "$returns" | grep -qx "$w" && continue
        echo " $retired " | grep -q " $w " || undeclared="$undeclared $w"
        # A retired entry earns its place with a one-line reason beside it.
        grep -qE "\"$w\", *//" "$CRASH_WORKER_TS" || unjustified="$unjustified $w"
    done
    for r in $retired; do
        echo "$worker" | grep -qx "$r" || dropped="$dropped $r"
    done

    [ -z "$missing$undeclared$unjustified$dropped" ] || fail "server/crash-worker/src/index.ts KNOWN_PLATFORMS: \
missing:$missing undeclared:$undeclared no reason comment:$unjustified retired but absent:$dropped"
}

@test "helix_self_update_asset maps each matrix platform to its own artifact, and borrows to built ones" {
    # shellcheck disable=SC1090
    source "$PLATFORM_SH"
    local matrix p b stem bad=""
    matrix=$(_release_matrix_platforms)
    [ -n "$matrix" ]
    for p in $matrix; do
        local boards="$p"
        [ "$p" = armv7 ] && boards="ad5m cc1"
        for b in $boards; do
            [ "$(helix_self_update_asset "$b")" = "helixscreen-$b.zip" ] || bad="$bad $b->$(helix_self_update_asset "$b")"
        done
    done
    [ -z "$bad" ] || fail "wrong asset:$bad"
    [ "$(helix_self_update_asset k1)" = "helixscreen-mips.zip" ]
    [ "$(helix_self_update_asset ad5x)" = "helixscreen-mips.zip" ]
    [[ "$(helix_self_update_asset m1)" =~ ^helixscreen-pi(32)?\.zip$ ]] || fail "m1 asset"
    for stem in mips pi pi32; do
        grep -qx "$stem" <<< "$matrix" || fail "borrow target '$stem' is not a release matrix platform"
    done
}
