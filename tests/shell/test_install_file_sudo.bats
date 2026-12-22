#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The install swap escalates only where a target's owner requires it. A
# self-update runs under systemd's NoNewPrivileges=true, where sudo cannot
# execute: an unconditional escalation fails a swap that would have worked on a
# user-owned parent, and a failed rollback leaves no install at all.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_RELEASE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    _has_no_new_privs() { return 1; }

    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export BACKUP_CONFIG=""
    export HELIX_ROLLBACK_CANDIDATES="$BATS_TEST_TMPDIR/no-rollback-mount"

    # A sudo that records the call and cannot run, as under NoNewPrivileges.
    printf '#!/bin/sh\necho "$*" >> "%s"\nexit 1\n' "$BATS_TEST_TMPDIR/sudo.log" \
        > "$BATS_TEST_TMPDIR/sudo"
    chmod +x "$BATS_TEST_TMPDIR/sudo"
    export SUDO="$BATS_TEST_TMPDIR/sudo"

    local new="$BATS_TEST_TMPDIR/staging/helixscreen"
    mkdir -p "$TMP_DIR" "$INSTALL_DIR/config" "$new/bin" "$new/ui_xml" "$new/assets"
    echo old > "$INSTALL_DIR/config/settings.json"
    echo old > "$INSTALL_DIR/marker"
    create_fake_aarch64_elf "$new/bin/helix-screen"
    chmod +x "$new/bin/helix-screen"
    echo new > "$new/marker"
    tar -czf "$TMP_DIR/helixscreen.tar.gz" -C "$BATS_TEST_TMPDIR/staging" helixscreen
}

never_escalated() {
    [ ! -e "$BATS_TEST_TMPDIR/sudo.log" ] || fail "sudo used on a user-owned tree: $(cat "$BATS_TEST_TMPDIR/sudo.log")"
}

@test "swap and cleanup on a user-owned parent never escalate" {
    run extract_release pi
    [ "$status" -eq 0 ] || fail "$output"
    cleanup_old_install
    [ "$(cat "$INSTALL_DIR/marker")" = new ]
    [ "$(cat "$INSTALL_DIR/config/settings.json")" = old ]
    never_escalated
}

@test "rollback on a user-owned parent never escalates" {
    # The move of the new tree into place fails, so the old one is put back.
    mv() {
        case "$1" in */extract*/helixscreen) return 1 ;; esac
        command mv "$@"
    }
    run extract_release pi
    [ "$status" -ne 0 ]
    [ "$(cat "$INSTALL_DIR/marker")" = old ]
    never_escalated
}
