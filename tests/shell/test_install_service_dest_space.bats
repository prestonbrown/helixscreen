#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The install directory is not the only filesystem an install writes to.
#
# On the K1, /usr/data is a multi-gigabyte ext4 (mmcblk0p10) and /etc/init.d is
# on the ~97MB root overlay (mmcblk0p9). check_disk_space measured only the
# former, so a K1 with a full overlay was told "3768MB available", had its stock
# UI stopped, downloaded 58MB, extracted, and only then died on
#     cp: write error: No space left on device
# leaving the printer with no screen and the user deleting print files on the
# partition that was never full.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LIB_DIR="$WORKTREE_ROOT/scripts/lib/installer"

setup() {
    load helpers

    unset _HELIX_COMMON_SOURCED _HELIX_REQUIREMENTS_SOURCED _HELIX_RELEASE_SOURCED \
          _HELIX_SERVICE_SOURCED
    export SUDO=""
    . "$LIB_DIR/common.sh"
    . "$LIB_DIR/requirements.sh"
    . "$LIB_DIR/release.sh"
    . "$LIB_DIR/service.sh"

    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }

    INSTALL_DIR="$BATS_TEST_TMPDIR/install/helixscreen"
    mkdir -p "$BATS_TEST_TMPDIR/install" "$BATS_TEST_TMPDIR/etc/init.d"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
}

# Force the destination onto a "different filesystem" than INSTALL_DIR.
# _fs_id itself is covered by test_install_swap_space.bats.
split_filesystems() {
    _fs_id() {
        case "$1" in
            *etc/init.d*|*systemd*) echo "overlayfs:/overlay" ;;
            *)                      echo "/dev/mmcblk0p10" ;;
        esac
    }
    _fs_free_mb() {
        case "$1" in
            *etc/init.d*|*systemd*) echo 0 ;;
            *)                      echo 3768 ;;
        esac
    }
}

# The probe

# A SysV self-update leaves an installed init script alone, so a full or
# read-only init dir only matters when the script is missing or must be edited.
sysv_self_update_unwritable() {
    split_filesystems
    dd() { return 1; }
    _systemd_is_init() { return 1; }
    export HELIX_SELF_UPDATE=1
    unset MIGRATE_FROM_DIR
    printf '#!/bin/sh\nDAEMON_DIR="%s"\nPLATFORM_HOOKS="${DAEMON_DIR}/platform/hooks.sh"\n' \
        "$INSTALL_DIR" > "$INIT_SCRIPT_DEST"
}

# A self-update writes no unit under systemd (its sandbox has /etc read-only),
# and under SysV leaves an installed init script alone unless it must edit it.
@test "check_service_dest_space: a self-update refuses only when it must write the service" {
    local state want
    while read -r state want; do
        (
            sysv_self_update_unwritable
            dd() { echo "probe-ran" >&2; return 1; }
            case "$state" in
                systemd) _systemd_is_init() { return 0; } ;;
                no-init-script) rm "$INIT_SCRIPT_DEST" ;;
                migrating) export MIGRATE_FROM_DIR="$BATS_TEST_TMPDIR/old/helixscreen" ;;
                stale-hooks) printf '#!/bin/sh\nPLATFORM_HOOKS="${DAEMON_DIR}/assets/config/platform/hooks.sh"\n' \
                    > "$INIT_SCRIPT_DEST" ;;
                bare-path) printf '#!/bin/sh\nexport PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}"\n' \
                    > "$INIT_SCRIPT_DEST" ;;
            esac

            run check_service_dest_space
            case "$want" in
                skips) [ "$status" -eq 0 ] && lacks "probe-ran" "$output" ;;
                warns) [ "$status" -eq 0 ] && contains "WARN: " "$output" &&
                    contains "$(dirname "$INIT_SCRIPT_DEST")" "$output" &&
                    lacks "Cannot write the service definition" "$output" ;;
                refuses) [ "$status" -eq 1 ] && contains "Cannot write the service definition" "$output" ;;
            esac
        ) || fail "$state should be: $want"
    done <<'EOF'
systemd skips
no-init-script refuses
installed warns
migrating refuses
stale-hooks refuses
bare-path warns
EOF
}

@test "install_service_sysv: after a refused probe the self-update leaves the bare PATH line alone" {
    sysv_self_update_unwritable
    printf '#!/bin/sh\nexport PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}"\n' > "$INIT_SCRIPT_DEST"
    chmod 755 "$INIT_SCRIPT_DEST"
    local before
    before=$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')

    check_service_dest_space
    [ "$SERVICE_DEST_WRITE_FAILED" = 1 ]
    run install_service_sysv

    [ "$status" -eq 0 ]
    [ "$before" = "$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')" ]
    contains "INFO: Leaving $INIT_SCRIPT_DEST as it is" "$output"
}

@test "_self_update_needs_service_write: a fresh install always writes the service" {
    sysv_self_update_unwritable
    unset HELIX_SELF_UPDATE

    run _self_update_needs_service_write
    [ "$status" -eq 0 ]
}

@test "check_service_dest_space: passes when the probe write succeeds, leaving no probe" {
    split_filesystems

    run check_service_dest_space
    [ "$status" -eq 0 ]
    contains "Service directory check" "$output"
    [ -z "$(ls -A "$BATS_TEST_TMPDIR/etc/init.d")" ]
}

# Redundant-check suppression

@test "check_service_dest_space: skips silently when both live on one filesystem" {
    # No split_filesystems: the real _fs_id sees one tmpdir filesystem.
    run check_service_dest_space
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

# The message has to send the user to the right partition

# "Clear space" on the roomy install partition will not help, so the refusal
# names the service filesystem and where to look on it.
@test "a full service filesystem is refused by name and leaves no probe" {
    split_filesystems
    dd() { return 1; }   # ENOSPC on the real thing
    mkdir -p "$BATS_TEST_TMPDIR/overlay/upper"
    _overlay_upperdir() { echo "$BATS_TEST_TMPDIR/overlay/upper"; }

    run check_service_dest_space
    [ "$status" -eq 1 ]
    contains "Cannot write the service definition" "$output"
    contains "overlayfs:/overlay" "$output"
    contains "will NOT help" "$output"
    contains "DIFFERENT filesystem" "$output"
    contains "du -k $BATS_TEST_TMPDIR/overlay/upper/*" "$output"
    [ -z "$(ls -A "$BATS_TEST_TMPDIR/etc/init.d")" ]
}

# _overlay_upperdir parsing

@test "_overlay_upperdir: the upperdir of an overlay mounted on / only" {
    local want root other got
    while IFS='|' read -r want root other; do
        printf '%s\n%s\n' "$root" "$other" > "$BATS_TEST_TMPDIR/mounts"
        got=$(_overlay_upperdir "$BATS_TEST_TMPDIR/mounts") || true
        [ "$got" = "$want" ] || fail "root mount '$root': got '$got'"
    done <<'EOF'
/overlay/upper|overlayfs:/overlay / overlay rw,lowerdir=/,upperdir=/overlay/upper,workdir=/overlay/work 0 0|/dev/mmcblk0p9 /overlay ext4 rw 0 0
|/dev/mmcblk0p2 / ext4 rw,relatime 0 0|/dev/mmcblk0p1 /boot vfat rw,relatime 0 0
|/dev/mmcblk0p2 / ext4 rw,relatime 0 0|overlay /var/lib/docker/overlay2/x/merged overlay rw,lowerdir=/a,upperdir=/b,workdir=/c 0 0
EOF
}

# Ordering: the refusal is worthless if it fires after the screen goes dark

# A refused space check or a failed download must exit with the stock UI still
# running, or the printer is left with no screen at all.
@test "main.sh checks space and downloads before it stops the stock UI or cleans up" {
    local step disk dl stop clean
    for step in "disk check_disk_space " "dl download_release " "stop stop_competing_uis" "clean clean_old_installation "; do
        printf -v "${step%% *}" '%s' "$(grep -n "^\s*${step#* }" "$LIB_DIR/main.sh" | head -1 | cut -d: -f1)"
    done
    [ -n "$disk" ] && [ -n "$dl" ] && [ -n "$stop" ] && [ -n "$clean" ]
    [ "$disk" -lt "$stop" ] && [ "$disk" -lt "$dl" ] && [ "$dl" -lt "$stop" ] && [ "$dl" -lt "$clean" ]
}

# The bundled installer is what users actually curl
