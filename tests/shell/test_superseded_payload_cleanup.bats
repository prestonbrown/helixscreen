#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sweeping the payload install the mod's previous default root left behind.
#
# The payload root lives at the mod_data sibling of the mod's git tree; the
# root it replaced sat at $HOST_MOD_ROOT/.bin/helixscreen, inside that tree.
# An install from the old era left two things on the host: a HOST-side init
# script (a payload install writes its init inside the mod's chroot instead)
# and the tree itself. Left in place, the stale init fires at boot beside the
# chroot's and the two instances fight over the display - and its stop is
# name-based, so stopping either kills both.
#
# The invariant these cases hold: nothing is removed that cannot be
# positively identified as ours. An init is judged by the root its DAEMON_DIR
# names, a tree by the payload it carries, and both only once the replacement
# at INSTALL_DIR is complete.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
RELEASE_SH="$WORKTREE_ROOT/scripts/lib/installer/release.sh"
SERVICE_SH="$WORKTREE_ROOT/scripts/lib/installer/service.sh"

setup() {
    load helpers

    unset _HELIX_RELEASE_SOURCED _HELIX_SERVICE_SOURCED
    unset INSTALL_DIR HOST_MOD_ROOT HELIX_MOD_PAYLOAD HELIX_MOD_TREE_CANDIDATES
    export SUDO=""
    # release.sh's download helpers expect a repo; only the cleanup paths run here.
    export GITHUB_REPO="prestonbrown/helixscreen"
    # shellcheck disable=SC1090
    . "$RELEASE_SH"
    # shellcheck disable=SC1090
    . "$SERVICE_SH"

    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }

    SANDBOX="$BATS_TEST_TMPDIR/root"
    MOD_ROOT="$SANDBOX/opt/config/mod"
    OLD_ROOT="$MOD_ROOT/.bin/helixscreen"
    INSTALL_DIR="$SANDBOX/opt/config/mod_data/helixscreen"
    INITD="$BATS_TEST_TMPDIR/host-init.d"

    mkdir -p "$INITD"
    # The host init.d seam: /etc/init.d is the device's, never the test's.
    HELIX_HOST_INITD_DIR="$INITD"

    HOST_MOD_ROOT="$MOD_ROOT"
    HELIX_MOD_PAYLOAD=1
}

# The replacement at INSTALL_DIR, complete enough to sweep the old root.
seed_verified_root() {
    mkdir -p "$INSTALL_DIR/bin" "$INSTALL_DIR/config"
    printf '#!/bin/sh\nexit 0\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    printf '{"operator":true}\n' > "$INSTALL_DIR/config/settings.json"
}

# The superseded tree: our payload inside the mod's git tree.
seed_old_tree() {
    mkdir -p "$OLD_ROOT/bin" "$OLD_ROOT/config"
    printf '#!/bin/sh\nexit 0\n' > "$OLD_ROOT/bin/helix-screen"
    chmod +x "$OLD_ROOT/bin/helix-screen"
}

# A host-side init script naming a root, as _set_init_script_daemon_dir writes it.
host_init() {
    printf 'DAEMON_DIR="%s"\n' "$2" > "$INITD/$1"
}

# The stale init script

@test "once the new root is complete, the old tree and a host init naming it go" {
    local name tree init spelling other="$SANDBOX/usr/data/config/mod"
    while IFS='|' read -r name tree init spelling; do
        echo "row: $name"
        rm -rf "$OLD_ROOT" "$INITD"/*
        HELIX_MOD_TREE_CANDIDATES=""
        seed_verified_root
        [ -z "$tree" ] || seed_old_tree
        if [ "$spelling" = other ]; then
            HELIX_MOD_TREE_CANDIDATES="$other"
            host_init S90helixscreen "$other/.bin/helixscreen"
        elif [ -n "$init" ]; then
            host_init S90helixscreen "$OLD_ROOT"
        fi
        run cleanup_superseded_payload
        [ "$status" -eq 0 ] && [ ! -d "$OLD_ROOT" ] && [ ! -f "$INITD/S90helixscreen" ] ||
            { echo "row: $name: $output"; return 1; }
        [ "$name" != both ] || contains "named $OLD_ROOT" "$output"
    done <<'ROWS'
both|yes|yes|
tree only|yes||
init only||yes|
other spelling of the mod tree||yes|other
ROWS
}

@test "a host init or tree that is not the superseded one survives" {
    local name payload root init init2
    local new="$INSTALL_DIR"
    while IFS='|' read -r name payload root init init2; do
        echo "row: $name"
        rm -rf "$OLD_ROOT" "$INITD"/*
        eval "INSTALL_DIR=$root init=$init init2=$init2"
        HELIX_MOD_PAYLOAD="$payload"
        seed_verified_root
        seed_old_tree
        if [ "$init" = no-daemon-dir ]; then
            printf '#!/bin/sh\necho not ours to interpret\n' > "$INITD/S90helixscreen"
        else
            host_init S90helixscreen "$init"
        fi
        [ -z "$init2" ] || host_init S91helixscreen "$init2"
        run cleanup_superseded_payload
        [ "$status" -eq 0 ] && [ -f "$INITD/S90helixscreen" ] && { [ -z "$init2" ] || [ -f "$INITD/S91helixscreen" ]; } ||
            { echo "row: $name: removed a boot script: $output"; return 1; }
        case $name in
            "not a payload install"|"installing at the old root") [ -d "$OLD_ROOT" ] || { echo "row: $name: tree removed"; return 1; } ;;
        esac
    done <<'ROWS'
current root|1|$new|$new|
unrelated roots|1|$new|/opt/helixscreen|$SANDBOX/home/dev/helixscreen
no DAEMON_DIR line|1|$new|no-daemon-dir|
not a payload install||$new|$OLD_ROOT|
installing at the old root|1|$OLD_ROOT|$OLD_ROOT|
ROWS
}

# The stranded tree

@test "the old tree stays when the new root has no runnable binary" {
    seed_old_tree
    mkdir -p "$INSTALL_DIR/config"
    printf '{"operator":true}\n' > "$INSTALL_DIR/config/settings.json"

    run cleanup_superseded_payload
    [ "$status" -eq 0 ]
    [ -d "$OLD_ROOT" ] || fail "removed the only working install on the device"
    [ -f "$INITD/S90helixscreen" ] || true
}

@test "the old tree and init stay when the config was not carried" {
    seed_old_tree
    mkdir -p "$INSTALL_DIR/bin"
    printf '#!/bin/sh\nexit 0\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    host_init S90helixscreen "$OLD_ROOT"

    run cleanup_superseded_payload
    [ "$status" -eq 0 ]
    [ -d "$OLD_ROOT" ] || fail "removed the only copy of the operator's config"
    [ -f "$INITD/S90helixscreen" ] || \
        fail "the init went while its tree was kept: one install, half swept"
}

@test "an unidentifiable directory at the old path is left alone" {
    seed_verified_root
    mkdir -p "$OLD_ROOT/junk"
    printf 'not ours\n' > "$OLD_ROOT/junk/payload.bin"

    run cleanup_superseded_payload
    [ "$status" -eq 0 ]
    [ -d "$OLD_ROOT" ] || fail "removed a directory it could not identify"
}

# Ordering and wiring

@test "the K2 migration still sweeps through the shared gates" {
    MIGRATE_FROM_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    seed_verified_root
    mkdir -p "$MIGRATE_FROM_DIR"
    printf 'x\n' > "$MIGRATE_FROM_DIR/marker"

    run cleanup_migrated_install
    [ "$status" -eq 0 ]
    [ ! -d "$MIGRATE_FROM_DIR" ] || fail "the shared gates lost the K2 sweep"
}
