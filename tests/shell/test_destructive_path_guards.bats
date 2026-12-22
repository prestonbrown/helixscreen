#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Guards on the two user-settable paths the installer destroys:
#
#   TMP_DIR      rm -rf "$TMP_DIR"                        (common.sh)
#   INSTALL_DIR  mv aside + rm -rf + config/ sibling sweep (release.sh, uninstall.sh)
#
# and on --clean's confirmation, which must not treat a non-TTY stdin as
# consent (the documented invocation is `curl … | sh -s -- --clean`, whose
# stdin is the pipe carrying the script).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    # _safe_remove_tmp_dir's mountpoint probe uses `stat -c '%d'`.
    install_gnu_stat_shim

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_PLATFORM_SOURCED
    export SUDO=""
    export TMP_DIR=""
    export INSTALL_DIR=""

    # common.sh owns the guards; platform.sh is their only caller. Production
    # always has both (bundle-installer.sh emits common.sh first), so tests
    # must load both or they exercise a shape that never ships.
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"

    # Capture log output so refusal messages are assertable. Must come AFTER
    # common.sh, which defines the real (stderr + ANSI) implementations.
    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }
    export -f log_info log_warn log_error log_success
}

# .helix-update-staging is the in-app updater's handoff (update_checker.cpp).
@test "validate_tmp_dir: scratch names are accepted, anything else refused" {
    local d want got
    while read -r d want; do
        run validate_tmp_dir "$d"
        [ "$status" -eq 0 ] && got=ok || got=refused
        [ "$got" = "$want" ] || fail "TMP_DIR=$d: $got, want $want ($output)"
        [ "$got" = ok ] || [[ "$output" == *"Refusing to use TMP_DIR='$d'"*helixscreen-install* ]] ||
            fail "TMP_DIR=$d: refusal says $output"
    done <<'EOF'
/tmp/helixscreen-install ok
/var/tmp/helixscreen-install ok
/home/pi/.helixscreen-install ok
/user-resource/helixscreen-install ok
/opt/helixscreen-install/ ok
/home/pi/.helix-update-staging ok
/mnt/UDISK refused
/home/pi refused
/ refused
/data refused
/usr/data refused
relative/helixscreen-install refused
/a/helixscreen-install/../.. refused
EOF
}

@test "validate_install_dir: platform paths are accepted, bare data directories refused" {
    local d want got
    while read -r d want; do
        run validate_install_dir "$d"
        [ "$status" -eq 0 ] && got=ok || got=refused
        [ "$got" = "$want" ] || fail "INSTALL_DIR=$d: $got, want $want ($output)"
        [ "$got" = ok ] || [[ "$output" == *"Refusing to use INSTALL_DIR='$d'"*"must contain 'helixscreen'"* ]] ||
            fail "INSTALL_DIR=$d: refusal says $output"
    done <<'EOF'
/opt/helixscreen ok
/srv/helixscreen ok
/usr/data/helixscreen ok
/userdata/helixscreen ok
/user-resource/helixscreen ok
/root/printer_software/helixscreen ok
/home/biqu/helixscreen ok
/home/pi refused
/mnt/UDISK refused
/usr/data refused
/ refused
EOF
}

# _safe_remove_tmp_dir — last line of defence on the actual rm -rf

@test "_safe_remove_tmp_dir: removes a properly named scratch dir" {
    local d="$BATS_TEST_TMPDIR/helixscreen-install"
    mkdir -p "$d/extract"
    touch "$d/extract/payload"

    _safe_remove_tmp_dir "$d"
    [ ! -d "$d" ]
}

@test "_safe_remove_tmp_dir: refuses to rm -rf a directory that is not ours" {
    local d="$BATS_TEST_TMPDIR/printer_data"
    mkdir -p "$d/config"
    echo "user gcode macros" > "$d/config/printer.cfg"

    run _safe_remove_tmp_dir "$d"
    [ "$status" -eq 0 ]
    [ -f "$d/config/printer.cfg" ]
    [[ "$output" == *"Refusing to rm -rf"* ]]
}

# A PATH holding only what _safe_remove_tmp_dir needs besides the probes, so
# neither mountpoint nor stat exists: Forge-X's BusyBox has neither applet.
no_mount_tools() {
    mkdir -p "$BATS_TEST_TMPDIR/minbin"
    ln -sf "$(command -v sed)" "$BATS_TEST_TMPDIR/minbin/sed"
    ln -sf "$(command -v rm)" "$BATS_TEST_TMPDIR/minbin/rm"
    mkdir -p "$BATS_TEST_TMPDIR/proc"
}

# _safe_remove_tmp_dir DIR with no mountpoint or stat, reading the mount
# table from $BATS_TEST_TMPDIR/proc/mounts.
remove_without_mount_tools() {
    PATH="$BATS_TEST_TMPDIR/minbin" HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc" \
        _safe_remove_tmp_dir "$1"
}

# Each row: mountpoint(1)'s exit status (- is no applet; 32 is "not one", 1 an
# error or BusyBox's "not one"), the mount table, sed, and what happens to the
# dir. The path holds a space, which the table spells \040.
@test "_safe_remove_tmp_dir: mountpoint answer and mount table decide, and doubt keeps the dir" {
    no_mount_tools
    local d="$BATS_TEST_TMPDIR/data part/helixscreen-install" minbin="$BATS_TEST_TMPDIR/minbin"
    local mp table sed_is want says phys
    while IFS='|' read -r mp table sed_is want says; do
        rm -rf "$d" "$d-2" "$BATS_TEST_TMPDIR/proc/mounts" "$minbin/mountpoint"
        mkdir -p "$d/extract/usb" "$d-2"
        touch "$d/payload"
        phys=$(cd "$d" && pwd -P)
        [ "$mp" = - ] || fake_mountpoint "$mp"
        rm -f "$minbin/sed"
        if [ "$sed_is" = broken ]; then
            printf '#!/bin/sh\nexit 1\n' > "$minbin/sed"
            chmod +x "$minbin/sed"
        else
            ln -s "$(command -v sed)" "$minbin/sed"
        fi
        case "$table" in
            absent) ;;
            empty) : > "$BATS_TEST_TMPDIR/proc/mounts" ;;
            *) { echo "/dev/root / ext4 rw 0 0"
                 case "$table" in
                     dir) mounts_line "$phys" ;;
                     # The parent is a mount, and the unescaped spelling of
                     # the dir is not how the table writes it.
                     parent) mounts_line "${phys%/*}"; printf 'tmpfs %s tmpfs rw 0 0\n' "$phys" ;;
                     inside) mounts_line "$phys/extract/usb" ;;
                     sibling) mounts_line "$phys-2" ;;
                 esac; } > "$BATS_TEST_TMPDIR/proc/mounts" ;;
        esac
        run remove_without_mount_tools "$d"
        [ "$status" -eq 0 ] || fail "$mp $table: status $status"
        if [ "$want" = removed ]; then
            [ ! -d "$d" ] || fail "mountpoint=$mp table=$table: kept: $output"
        else
            [ -f "$d/payload" ] && [[ "$output" == *"$says"* ]] ||
                fail "mountpoint=$mp table=$table sed=$sed_is: want kept ($says): $output"
        fi
    done <<'EOF'
-|dir|ok|kept|Refusing to rm -rf mountpoint
-|parent|ok|removed|
-|absent|ok|kept|cannot tell whether it is a mountpoint
-|empty|ok|kept|cannot tell whether it is a mountpoint
32|dir|ok|kept|Refusing to rm -rf mountpoint
1|absent|ok|kept|cannot tell whether it is a mountpoint
1|root|ok|removed|
32|inside|ok|kept|a filesystem is mounted inside it
32|sibling|ok|removed|
-|root|broken|kept|cannot tell whether it is a mountpoint
EOF
}

# A mountpoint(1) on the minimal PATH that exits with status $1 whatever it
# is asked: 0 is "a mountpoint", 32 util-linux's "not one", 1 an error (or
# BusyBox's "not one").
fake_mountpoint() {
    printf '#!/bin/sh\nexit %s\n' "$1" > "$BATS_TEST_TMPDIR/minbin/mountpoint"
    chmod +x "$BATS_TEST_TMPDIR/minbin/mountpoint"
}

# The mount table line for a mount at PATH, escaped the way the kernel writes it.
mounts_line() {
    printf '/dev/mmcblk0p7 %s ext4 rw 0 0\n' "$(printf '%s' "$1" | sed 's/ /\\040/g')"
}

# Wiring: the guards actually gate the code paths that honour the overrides

@test "detect_tmp_dir: aborts on an unsafe user override instead of using it" {
    export TMP_DIR="/home/pi"
    run detect_tmp_dir
    [ "$status" -ne 0 ]
    [[ "$output" == *"Refusing to use TMP_DIR"* ]]
}

@test "detect_pi_install_dir: aborts on an unsafe user override" {
    _USER_INSTALL_DIR="/home/pi"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    mkdir -p "$KLIPPER_HOME/klipper"

    run detect_pi_install_dir
    [ "$status" -ne 0 ]
    [[ "$output" == *"Refusing to use INSTALL_DIR"* ]]
}

@test "detect_pi_install_dir: still honours a safe user override" {
    _USER_INSTALL_DIR="/custom/path/helixscreen"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    mkdir -p "$KLIPPER_HOME/klipper"

    detect_pi_install_dir
    [ "$INSTALL_DIR" = "/custom/path/helixscreen" ]
}

# --clean confirmation (uninstall.sh)

load_uninstall_module() {
    unset _HELIX_UNINSTALL_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
}

# uninstall's own-root sweep entry (helix_install_dirs_for_run)
#
# uninstall rm -rf's every entry of the list; INSTALL_DIR joins it only when
# every guard in _uninstall_own_root_ok holds.

_load_uninstall() {
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
    export HELIX_INSTALL_DIRS="/opt/helixscreen"
    unset HOST_MOD_ROOT HOST_MOD_CHROOT
}

# A directory holding our binary, the shape every accepted root has.
_seed_root() {
    mkdir -p "$1/bin"
    : > "$1/bin/helix-screen"
    chmod +x "$1/bin/helix-screen"
}

# The sweeps rm -rf every entry and iterate the list unquoted, so a root with a
# space or glob would reach a different directory. INSTALL_DIR joins only when
# every guard holds.
@test "uninstall sweep: only a real, plain, unlisted helixscreen root joins the list" {
    _load_uninstall
    local t="$BATS_TEST_TMPDIR" root
    _seed_root "$t/home/pi/helixscreen"
    _seed_root "$t/home/helixscreen"
    _seed_root "$t/srv/helixscreen"
    _seed_root "$t/data/helixscreen"
    _seed_root "$t/linked/pi/helixscreen"
    _seed_root "$t/mnt/usb drive/helixscreen"
    _seed_root "$t/mnt/usb*/helixscreen"
    _seed_root "$t/home/pi/helixscreen-old"
    mkdir -p "$t/bare/helixscreen/bin" "$t/link" "$t/opt"
    ln -s "$t/data/helixscreen" "$t/link/helixscreen"
    ln -s "$t/linked/pi" "$t/link/pi"
    ln -s "$t/home/pi/helixscreen" "$t/opt/helixscreen"

    joins() { # root want(yes|no) [fixed list]
        HELIX_INSTALL_DIRS="${3:-/opt/helixscreen}" INSTALL_DIR="$1"
        local want="$HELIX_INSTALL_DIRS"
        [ "$2" = no ] || want="$want ${1%//}"
        run helix_install_dirs_for_run
        [ "$output" = "$want" ] || fail "INSTALL_DIR=$1: [$output], want [$want]"
    }
    joins "$t/home/pi/helixscreen" yes
    joins "$t/home/pi/helixscreen//" yes
    HOME="$t/home/helixscreen" joins "$t/home/helixscreen" no
    KLIPPER_HOME="$t/srv/helixscreen" joins "$t/srv/helixscreen" no
    joins / no
    joins "$t/link/helixscreen" no
    joins "$t/link/pi/helixscreen" no
    joins "$t/mnt/usb drive/helixscreen" no
    joins "$t/mnt/usb*/helixscreen" no
    joins "$t/home/pi/helixscreen" no "$t/opt/helixscreen"
    joins "$t/bare/helixscreen" no
    joins "$t/home/pi/helixscreen-old" no
}
