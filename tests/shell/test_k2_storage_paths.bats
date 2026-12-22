#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The K2 keeps its bulk storage on /mnt/UDISK (27.5GB). Both /opt (where
# HelixScreen installs) and /usr/data are on the root overlay, which is ~240MB
# and 68% full before we add anything. Anything of ours that grows must live on
# /mnt/UDISK, and the cache we used to write to /usr/data must be reclaimed.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
PLATFORM_SH="$WORKTREE_ROOT/scripts/lib/installer/platform.sh"

setup() {
    load helpers

    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_RELEASE_SOURCED
    export SUDO=""
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"

    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }
}

# Reclaiming the cache the old builds left on the overlay

@test "k2 declares the stale cache dir and the leaked scratch dirs for cleanup" {
    run platform_branch k2 "$PLATFORM_SH"
    [ "$status" -eq 0 ]
    echo "$output" | grep -q 'STALE_CACHE_DIRS=.*/usr/data/helixscreen/cache'
    echo "$output" | grep -q 'STALE_CACHE_DIRS=.*helixscreen-install'
}

@test "cleanup removes every declared cache and scratch dir, contents and all" {
    local t="$BATS_TEST_TMPDIR" d
    local declared="$t/usr/data/helixscreen/cache $t/two/cache $t/usr/data/helixscreen-install $t/opt/.helixscreen-install"
    for d in $declared; do mkdir -p "$d/sub" && echo x > "$d/sub/file"; done

    STALE_CACHE_DIRS="$declared" TMP_DIR=""
    cleanup_stale_cache_dirs

    for d in $declared; do [ ! -e "$d" ] || fail "left behind: $d"; done
}

# Only a path ending in a cache or scratch name is removed: an unguarded rm -rf
# wipes a K2's /mnt/UDISK mount root.
@test "cleanup refuses a mount root, /cache and printer_data" {
    local t="$BATS_TEST_TMPDIR" victim
    mkdir -p "$t/mnt/UDISK/printer_data"
    echo important > "$t/mnt/UDISK/printer_data/printer.cfg"
    for victim in "$t/mnt/UDISK" /cache "$t/mnt/UDISK/printer_data"; do
        STALE_CACHE_DIRS="$victim" TMP_DIR=""
        run cleanup_stale_cache_dirs
        contains "efus" "$output"
        [ -f "$t/mnt/UDISK/printer_data/printer.cfg" ] || fail "removed under $victim"
    done
}

# The declared list can name the very dir detect_tmp_dir just picked.
@test "cleanup NEVER removes the scratch dir this run is staging into, slash or not" {
    local active="$BATS_TEST_TMPDIR/mnt/UDISK/helixscreen-install" suffix
    mkdir -p "$active/helixscreen/bin"
    echo binary > "$active/helixscreen/bin/helix-screen"
    for suffix in "" /; do
        STALE_CACHE_DIRS="$active" TMP_DIR="$active$suffix"
        cleanup_stale_cache_dirs
        [ -f "$active/helixscreen/bin/helix-screen" ] || fail "removed with TMP_DIR=$TMP_DIR"
    done
}
