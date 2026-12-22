#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The install swap must know whether it is renaming or copying.
#
# `mv` within one filesystem is a rename and needs no free space. Across
# filesystems it is a copy-then-delete needing the whole tree's worth — and the
# staging dir routinely lives on a different partition now (the K2 stages on
# /mnt/UDISK and installs to /opt, because /opt is a 240MB overlay). Phase 4
# sizes this before the old install is moved aside; its tight path then
# relocates that old install off-partition and assumes the freed space is
# enough, which is false when the new tree is much larger than the old one.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
RELEASE_SH="$WORKTREE_ROOT/scripts/lib/installer/release.sh"

setup() {
    load helpers

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_RELEASE_SOURCED
    export SUDO=""
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$RELEASE_SH"

    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }
}

@test "_fs_id: one non-numeric identity per filesystem" {
    mkdir -p "$BATS_TEST_TMPDIR/a" "$BATS_TEST_TMPDIR/b"
    local id
    id=$(_fs_id "$BATS_TEST_TMPDIR/a")
    [ -n "$id" ]
    [ "$id" = "$(_fs_id "$BATS_TEST_TMPDIR/b")" ]
    # Without df -P a long device name wraps and a block count comes back.
    echo "$id" | refute_grep '^[0-9][0-9]*$'
    [ ! -d /dev/shm ] || [ "$id" != "$(_fs_id /dev/shm)" ]
}

# A fabricated zero turns the guard into `free < 10`, which passes on any
# healthy filesystem and lets the install die mid-copy.
@test "_tree_size_mb and _fs_free_mb: a measurement, or nothing, never a made-up zero" {
    mkdir -p "$BATS_TEST_TMPDIR/tree"
    dd if=/dev/zero of="$BATS_TEST_TMPDIR/tree/blob" bs=1M count=6 2>/dev/null
    [ "$(_tree_size_mb "$BATS_TEST_TMPDIR/tree")" -ge 5 ]
    [ "$(_fs_free_mb "$BATS_TEST_TMPDIR")" -ge 0 ]
    [ -z "$(_tree_size_mb "$BATS_TEST_TMPDIR/no/such/dir")" ]
    [ -z "$(_fs_free_mb "$BATS_TEST_TMPDIR/no/such/dir")" ]
}

# _check_swap_space — the decision itself

# filesystem: same, split, or unnamed (df cannot say, so a rename is unproven).
# Unmeasured or non-numeric figures warn and proceed: under set -eu dash aborts
# on them inside the window with no install in place.
@test "_check_swap_space: the verdict by filesystem, size and free space" {
    local fs size free want says
    while IFS='|' read -r fs size free want says; do
        case "$fs" in
            same) _fs_id() { echo one; } ;;
            split) _fs_id() { echo "fs-$1"; } ;;
            unnamed) _fs_id() { echo ""; } ;;
        esac
        eval "_tree_size_mb() { echo '$size'; }; _fs_free_mb() { echo '$free'; }"
        run _check_swap_space /src /dst
        [ "$status" -eq "$want" ] && [[ "$output" == *"$says"* ]] ||
            fail "$fs size=$size free=$free: status $status: $output"
        [ "$fs" != same ] || [ -z "$output" ] || fail "same filesystem was measured: $output"
    done <<'EOF'
same|100|0|0|
split|50|500|0|Cross-filesystem install swap
split|100|40|1|Not enough space to install
split|100|109|1|Not enough space to install
split|100|110|0|
split||500|0|Could not measure free space
split|50||0|Could not measure free space
unnamed|100|20|1|Not enough space to install
split|du: cannot access|500|0|Could not measure free space
split|50|N/A|0|Could not measure free space
split|12.5|500|0|Could not measure free space
EOF
    _fs_id() { echo "fs-$1"; }
    _tree_size_mb() { echo 100; }
    _fs_free_mb() { echo 40; }
    run _check_swap_space /src /dst
    contains "100MB" "$output"
    contains "40MB" "$output"
}

@test "the swap refuses BEFORE the mv and restores the backup" {
    # Between "old install moved aside" and "new install in place" the box has
    # no install; any bail in that window must put the old one back.
    local phase5 check_line mv_line
    phase5=$(awk '/Phase 5: Move new install into place/,/Phase 6/' "$RELEASE_SH")
    [ -n "$phase5" ]
    echo "$phase5" | grep -q '_restore_install_backup "space check"'
    check_line=$(echo "$phase5" | grep -n '_check_swap_space' | head -1 | cut -d: -f1)
    mv_line=$(echo "$phase5" | grep -n 'mv "${new_install}"' | head -1 | cut -d: -f1)
    [ -n "$check_line" ] && [ -n "$mv_line" ]
    [ "$check_line" -lt "$mv_line" ]
}

# _restore_install_backup

@test "_restore_install_backup: puts the previous install back over a partial new one" {
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export INSTALL_BACKUP="$BATS_TEST_TMPDIR/opt/helixscreen.old"
    mkdir -p "$INSTALL_BACKUP/bin" "$INSTALL_DIR/bin"
    echo old > "$INSTALL_BACKUP/bin/helix-screen"
    echo partial > "$INSTALL_DIR/bin/helix-screen"

    _restore_install_backup "test"

    [ "$(cat "$INSTALL_DIR/bin/helix-screen")" = "old" ]
    [ ! -d "$INSTALL_BACKUP" ]
}

@test "_restore_install_backup: only removes a helixscreen-rollback offsite dir" {
    # The guard that exists because TMP_DIR=/mnt/UDISK once wiped a K2's whole
    # user partition. A mount root named anything else must survive.
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export HELIX_OFFSITE_ROLLBACK_DIR="$BATS_TEST_TMPDIR/mnt/UDISK"
    export INSTALL_BACKUP="$HELIX_OFFSITE_ROLLBACK_DIR/helixscreen"
    # Phase 5 mkdir -p's the install parent before any rollback can run.
    mkdir -p "$(dirname "$INSTALL_DIR")"
    mkdir -p "$INSTALL_BACKUP/bin" "$HELIX_OFFSITE_ROLLBACK_DIR/printer_data"
    echo old > "$INSTALL_BACKUP/bin/helix-screen"
    echo cfg > "$HELIX_OFFSITE_ROLLBACK_DIR/printer_data/printer.cfg"

    _restore_install_backup "test"

    [ -d "$HELIX_OFFSITE_ROLLBACK_DIR" ]
    [ -f "$HELIX_OFFSITE_ROLLBACK_DIR/printer_data/printer.cfg" ]
}

@test "_check_swap_space: survives non-numeric input under a real 'set -eu' dash" {
    # The abort only reproduces in a POSIX shell with -e -u, which is what
    # install-dev.sh actually sets. bats runs bash, so drive dash directly.
    command -v dash >/dev/null 2>&1 || skip "dash not installed"

    cat > "$BATS_TEST_TMPDIR/probe.sh" << 'PROBE'
set -eu
log_warn()  { echo "WARN: $*"; }
log_error() { echo "ERROR: $*"; }
log_info()  { echo "INFO: $*"; }
. "$1"
_fs_id()        { echo "fs-$1"; }
_tree_size_mb() { echo "du: cannot access"; }
_fs_free_mb()   { echo 500; }
_check_swap_space /src /dst
echo "SURVIVED rc=$?"
PROBE

    run dash "$BATS_TEST_TMPDIR/probe.sh" "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    echo "$output" | grep -q 'SURVIVED'
    echo "$output" | refute_grep 'Illegal number'
}
