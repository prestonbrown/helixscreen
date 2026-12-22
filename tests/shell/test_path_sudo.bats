#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for path_sudo() vs file_sudo() in common.sh.
#
# The two answer different questions and are not interchangeable:
#
#   file_sudo <p>  can I WRITE INTO p?      → tests p itself when it exists
#   path_sudo <p>  can I RENAME or REMOVE p? → always tests p's PARENT
#
# rename(2) and unlink(2) mutate the parent's directory entries, not the target,
# so a user-owned directory inside a root-owned parent is writable and still
# cannot be moved or deleted. That is the /opt/helixscreen layout exactly: the
# unit's ExecStartPre chowns the install dir to the service user while /opt stays
# root-owned. Asking file_sudo about the install dir there returns "" and the
# swap runs bare, failing with:
#
#   mv: cannot move '/opt/helixscreen' to '/opt/helixscreen.old': Permission denied

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    load helpers
    # AFTER the last `load helpers` — helpers.bash exports SUDO="" as a no-op
    # stub, so setting it any earlier is silently undone and every case below
    # would assert against an empty escalation prefix.
    SUDO="sudo"

    # Without this the cases asserting an empty result pass against a MISSING
    # path_sudo: $(undefined_command) is also "".
    declare -F path_sudo >/dev/null || {
        echo "path_sudo is not defined in common.sh" >&2
        return 1
    }

    # A writable target inside a NON-writable parent — the shape that breaks.
    PARENT="$BATS_TEST_TMPDIR/ro-parent"
    TARGET="$PARENT/helixscreen"
    mkdir -p "$TARGET"
    chmod 0500 "$PARENT"
}

teardown() {
    chmod 0700 "$PARENT" 2>/dev/null || true
}

# --- The bug this helper exists for ---

# path_sudo asks about the parent, where a rename or removal happens; file_sudo
# asks about the file, which is the wrong question for that.
@test "path_sudo escalates exactly when the target's parent is not writable" {
    [ "$(id -u)" != "0" ] || skip "running as root: -w ignores permission bits"
    local fn parent_mode target_mode target sudo want
    while IFS='|' read -r fn parent_mode target_mode target sudo want; do
        chmod "$parent_mode" "$PARENT"
        chmod "$target_mode" "$TARGET" 2>/dev/null || true
        SUDO="$sudo"
        [ "$($fn "$PARENT/$target")" = "$want" ] ||
            { echo "row: $fn $parent_mode $target_mode $target '$sudo'"; return 1; }
        chmod 0700 "$PARENT"; chmod 0700 "$TARGET"
    done <<'ROWS'
path_sudo|0500|0700|helixscreen|sudo|sudo
file_sudo|0500|0700|helixscreen|sudo|
path_sudo|0700|0700|helixscreen|sudo|
path_sudo|0500|0700|not-there|sudo|sudo
path_sudo|0700|0500|helixscreen|sudo|
path_sudo|0500|0700|helixscreen||
ROWS
}

# --- Agreement where both are right ---

# --- Call-site coverage ---

@test "the install-root swap uses path_sudo, not file_sudo" {
    # mv "${INSTALL_DIR}" "$INSTALL_BACKUP" renames the install root. Both the
    # roomy (same-fs) and off-partition branches do it.
    local release="$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    ! grep -E 'file_sudo "\$\{INSTALL_DIR\}"\) mv "\$\{INSTALL_DIR\}"' "$release"
    [ "$(grep -cE 'path_sudo "\$\{INSTALL_DIR\}"\) mv "\$\{INSTALL_DIR\}"' "$release")" = "2" ]
}
