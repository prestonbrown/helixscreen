#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for platform detection and per-platform paths in platform.sh

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    skip_line_tracking

    # Reset globals before each test
    KLIPPER_USER=""
    KLIPPER_HOME=""
    INIT_SCRIPT_DEST=""
    PREVIOUS_UI_SCRIPT=""
    AD5M_FIRMWARE=""
    K1_FIRMWARE=""
    INSTALL_DIR="/opt/helixscreen"
    TMP_DIR=""

    # Source common.sh + host_profile.sh + platform.sh (skip source guards by
    # unsetting them), in the bundle's module order. platform.sh's
    # set_install_paths/detect_tmp_dir gates call common.sh's name validators
    # AND host_profile.sh's mod-ownership guard; the bundled installer always
    # carries all three.
    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # common.sh defines the real log_* (they print to stderr, which bats folds
    # into $output). Restore helpers.bash's silent stubs.
    load helpers

    mkdir -p "$BATS_TEST_TMPDIR/etc"
    # ff_machine_id's chroot fallback reads os-release through this override
    # (same seam as moonraker.sh); point it at the sandbox copy so the suite
    # never consults the host's real codename.
    export OS_RELEASE_FILE="$BATS_TEST_TMPDIR/etc/os-release"
}

# Run a shipped detector from platform.sh against a fake root: every absolute
# path it reads is moved under the root, and PATH holds only what a row provides.
# Args: function arch kernel getconf-bits("-" = no getconf) item...
# Items: /dir/  /file=content  /executable  cmd:dpkg  cmd:systemctl  cmd:file=BITS
detect_on() {
    local fn="$1" arch="$2" kernel="$3" bits="$4" item path f
    local root="$BATS_TEST_TMPDIR/root" bin="$BATS_TEST_TMPDIR/detect-bin"
    shift 4
    rm -rf "$root" "$bin"
    mkdir -p "$root" "$bin"
    for f in grep cat tr; do ln -s "$(command -v "$f")" "$bin/$f"; done
    printf '#!/bin/sh\nif [ "$1" = -r ]; then echo "%s"; else echo "%s"; fi\n' "$kernel" "$arch" > "$bin/uname"
    [ "$bits" = - ] || printf '#!/bin/sh\necho %s\n' "$bits" > "$bin/getconf"
    for item in "$@"; do
        case $item in
            cmd:dpkg) printf '#!/bin/sh\n' > "$bin/dpkg" ;;
            cmd:systemctl) printf '#!/bin/sh\necho "algo_app.service enabled"\n' > "$bin/systemctl" ;;
            cmd:file=*) printf '#!/bin/sh\necho "ELF %s LSB executable"\n' "${item#*=}" > "$bin/file" ;;
            */) mkdir -p "$root$item" ;;
            *=*) path=${item%%=*}; mkdir -p "$root${path%/*}"; echo "${item#*=}" > "$root$path" ;;
            *) mkdir -p "$root${item%/*}"; touch "$root$item"; chmod +x "$root$item" ;;
        esac
    done
    chmod +x "$bin"/*
    for f in _is_qidi_hostname _is_qidi_class_sbc detect_platform detect_mod_flavor detect_ad5m_firmware; do
        sed -n "/^$f()/,/^}/p" "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    done | sed -E "s#([ \"])/(usr|etc|mnt|home|oem|lib|proc|opt|root|ZMOD)\b#\1$root/\2#g" > "$BATS_TEST_TMPDIR/detect.sh"
    # env -i drops the suite's exported functions, which would answer command -v.
    /usr/bin/env -i PATH="$bin" HOST_MOD_ROOT="${HOST_MOD_ROOT:-}" HOST_MOD_CHROOT="${HOST_MOD_CHROOT:-}" \
        "$BASH" -c 'log_warn() { :; }; . "$1"; "$2"' _ "$BATS_TEST_TMPDIR/detect.sh" "$fn"
}

@test "detect_platform answers for each kind of host" {
    local deb="/etc/os-release=ID=debian" other="/etc/os-release=ID=exoticlinux"
    local br="/etc/os-release=ID=buildroot" algo="/etc/systemd/system/algo_app.service"
    local name arch kernel bits want items got
    while IFS='|' read -r name arch kernel bits want items; do
        # shellcheck disable=SC2086
        got=$(detect_on detect_platform "$arch" "$kernel" "$bits" $items)
        [ "$got" = "$want" ] || { echo "row: $name: got '$got', want '$want'"; return 1; }
    done <<ROWS
cc1|armv7l|5.4.61|32|cc1|/usr/bin/update-cosmos
k2 OpenWrt|armv7l|5.4.61|32|k2|/mnt/UDISK/ /etc/os-release=NAME="OpenWrt"
k2 Tina|armv7l|5.4.61|32|k2|/mnt/UDISK/ /etc/os-release=NAME="Tina_Linux"
k2 printer_data|armv7l|5.4.61|32|k2|/mnt/UDISK/printer_data/ $br
k2 creality|armv7l|5.4.61|32|k2|/mnt/UDISK/creality/ $br
empty UDISK|armv7l|5.4.61|32|ad5m|/mnt/UDISK/ $br
ad5m|armv7l|5.4.61|32|ad5m|
ad5x stock|mips|5.4|32|ad5x|/usr/data/ /usr/prog/
ad5x zmod|mips|5.4|32|ad5x|/usr/data/ /ZMOD=1
ad5x before k1|mips|5.4|32|ad5x|/usr/data/pellcorp/ /usr/data/klipper/ /usr/prog/ $br
mips, data only|mips|5.4|32|unsupported|/usr/data/
ad5x files, arm|armv7l|6.1|32|unsupported|/usr/data/ /usr/prog/
k1 Simple AF|mips|4.4|32|k1|/usr/data/pellcorp/ /usr/data/printer_data/ $br
k1 stock|mips|4.4|32|k1|/usr/bin/get_sn_mac.sh /usr/data/creality/userdata/config/system_config.json $br
k1 one sign|mips|4.4|32|unsupported|/usr/data/klipper/ $br
u1 lava+oem|aarch64|6.1|64|snapmaker-u1|/home/lava/ /oem/ $deb
u1 lava+unisrv|aarch64|6.1|64|snapmaker-u1|/home/lava/ /usr/bin/unisrv $deb
u1 soc+oem|aarch64|6.1|64|snapmaker-u1|/oem/ /proc/device-tree/compatible=rockchip,rk3562 $deb
u1 one sign|aarch64|6.1|64|pi|/home/lava/ $deb
m1 etc unit|aarch64|6.1|64|m1|$algo $deb
m1 lib unit|armv7l|6.1|32|m1|/lib/systemd/system/algo_app.service $deb
m1 listed unit|aarch64|6.1|64|m1|cmd:systemctl $deb
QIDI Q2 mks|aarch64|6.1|64|pi|$algo /etc/hostname=linaro-alip /home/mks/ $deb
QIDI Q2 qidi|aarch64|6.1|64|pi|$algo /etc/hostname=linaro-alip /home/qidi/ $deb
QIDI Plus 5|aarch64|6.1|64|pi|$algo /etc/hostname=qidi-plus5 /home/qidi/ $deb
makerbase-client alone|aarch64|6.1|64|pi|/etc/systemd/system/makerbase-client.service $deb
Armbian Ubuntu|aarch64|6.1|64|pi|/etc/os-release=ID=ubuntu
Armbian|aarch64|6.1|64|pi|/etc/os-release=ID=armbian
Raspbian|aarch64|6.1|64|pi|/etc/os-release=ID=raspbian
ID_LIKE only|aarch64|6.1|64|pi|/etc/os-release=ID_LIKE=debian
dpkg alone|aarch64|6.1|64|pi|cmd:dpkg
unknown with dpkg|aarch64|6.1|64|pi|cmd:dpkg $other
home pi|aarch64|6.1|64|pi|/home/pi/ $other
home mks|aarch64|6.1|64|pi|/home/mks/ $other
home biqu|aarch64|6.1|64|pi|/home/biqu/ $other
home qidi|aarch64|6.1|64|pi|/home/qidi/ $other
unknown ARM64|aarch64|6.1|64|unsupported|$other
unknown ARM32|armv7l|6.1|32|unsupported|
64-bit kernel, 32-bit userspace|aarch64|6.1|32|pi32|$deb
armv7l Pi|armv7l|6.1|32|pi32|$deb
file says 32|aarch64|6.1|-|pi32|cmd:file=32-bit $deb
file says 64|aarch64|6.1|-|pi|cmd:file=64-bit $deb
no probe, aarch64|aarch64|6.1|-|pi|$deb
no probe, armv7l|armv7l|6.1|-|pi32|$deb
x86_64|x86_64|6.8|64|x86|
i686|i686|6.8|32|x86|
other CPU|riscv64|6.8|64|unsupported|$deb
ROWS
}

@test "detect_mod_flavor answers from the probe, then the marker files" {
    local name fn root chroot want items got
    while IFS='|' read -r name fn root chroot want items; do
        # shellcheck disable=SC2086
        got=$(HOST_MOD_ROOT="$root" HOST_MOD_CHROOT="$chroot" detect_on "$fn" mips 5.4 32 $items)
        [ "$got" = "$want" ] || { echo "row: $name: got '$got', want '$want'"; return 1; }
    done <<'ROWS'
probed tree|detect_mod_flavor|/d/mod||forge_x|/ZMOD=1
probed forge-x chroot|detect_mod_flavor||/d/.forge-x|forge_x|/ZMOD=1
zmod chroot alone|detect_mod_flavor||/d/.zmod|stock|
ZMOD marker|detect_mod_flavor|||zmod|/ZMOD=1
ZMOD before klipper_mod|detect_ad5m_firmware|||zmod|/ZMOD=1 /root/printer_software/
klipper_mod 00.05|detect_mod_flavor|||klipper_mod|/root/printer_software/
klipper_mod chroot|detect_mod_flavor|||klipper_mod|/mnt/data/.klipper_mod/
forge-x overlay|detect_mod_flavor|||forge_x|/opt/config/mod/.root/
no evidence|detect_mod_flavor|||stock|
ROWS
}

# AD5X platform detection tests

@test "set_install_paths picks the root, service script and Klipper home per platform" {
    detect_tmp_dir() { TMP_DIR="/tmp/helixscreen-install"; }
    local platform flavor want got
    while IFS='|' read -r platform flavor want; do
        got=$(
            HOST_INSTALL_ROOT="" HELIX_MOD_PAYLOAD=""
            KLIPPER_HOME=/root KLIPPER_USER=root INIT_SYSTEM=""
            set_install_paths "$platform" "$flavor" >/dev/null
            echo "$INSTALL_DIR|$INIT_SCRIPT_DEST|$KLIPPER_HOME|$KLIPPER_USER|$PREVIOUS_UI_SCRIPT|${STATE_ROOT:-}|${PREVIOUS_STATE_ROOT:-}|${STALE_CACHE_DIRS:-}"
        )
        [[ "$got" == $want ]] || { echo "row: $platform $flavor: got '$got', want '$want'"; return 1; }
    done <<'ROWS'
ad5x||/srv/helixscreen|/etc/init.d/S80helixscreen|*|*||*
ad5m|zmod|/srv/helixscreen|/etc/init.d/S80helixscreen|*|*||*
ad5m|forge_x|*|*|/root|*|*|/data/.helixscreen|/data/helixscreen|/data/helixscreen/cache
k2||/mnt/UDISK/helixscreen|/etc/init.d/S99helixscreen|/mnt/UDISK|root|*
k1|stock_klipper|/usr/data/helixscreen|*|/usr/data|*
snapmaker-u1||/userdata/helixscreen|*|/home/lava|root|*
ROWS
}

# Creator 5 / Creator 5 Pro board naming (issue 1714)
#
# The Creator 5 boards are MIPS FlashForge machines with the AD5X's exact
# layout, payload and Z-Mod install shape, so detect_platform keeps returning
# "ad5x" for them. The stock firmware names the board in
# /usr/prog/app_startup.sh's MACHINE= line; ff_machine_id reads it so the
# user-facing messages can name the actual board. Inside the Z-Mod chroot
# (where the installer must run) that file is unreachable, and the name rides
# in the first word of the chroot os-release's VERSION_CODENAME instead.

@test "C5: ff_machine_id reads app_startup.sh first, then the chroot codename" {
    local machine codename want got
    while IFS='|' read -r machine codename want; do
        export HELIX_FF_MACHINE_FILE="$BATS_TEST_TMPDIR/app_startup.sh"
        rm -f "$HELIX_FF_MACHINE_FILE"
        [ "$machine" = - ] || printf 'MACHINE=%b\n' "$machine" > "$HELIX_FF_MACHINE_FILE"
        { echo 'ID=buildroot'; [ -z "$codename" ] || echo "VERSION_CODENAME=\"$codename\""; } > "$OS_RELEASE_FILE"
        got=$(ff_machine_id)
        [ "$got" = "$want" ] || { echo "row: $machine/$codename: got '$got', want '$want'"; return 1; }
    done <<'ROWS'
AD5X||AD5X
Creator5||Creator5
Creator5Pro||Creator5Pro
Creator5Pro \r||Creator5Pro
GuimeraX||
-||
-|Creator5Pro 1.7.3|Creator5Pro
-|Creator5 1.7.3|Creator5
-|AD5X 1.2.3|AD5X
-|bookworm|
AD5X|Creator5Pro 1.7.3|AD5X
ROWS
    echo 'ID=buildroot' > "$OS_RELEASE_FILE"
    export HELIX_FF_MACHINE_FILE="$BATS_TEST_TMPDIR"
    got=$(ff_machine_id)
    [ -z "$got" ] || { echo "row: unreadable path: got '$got'"; return 1; }
}

@test "C5: ad5x_board_name gives each MACHINE value its display name" {
    local machine want got
    while IFS='|' read -r machine want; do
        export HELIX_FF_MACHINE_FILE="$BATS_TEST_TMPDIR/app_startup.sh"
        rm -f "$HELIX_FF_MACHINE_FILE"
        [ "$machine" = - ] || echo "MACHINE=$machine" > "$HELIX_FF_MACHINE_FILE"
        got=$(ad5x_board_name)
        [ "$got" = "$want" ] || { echo "row: $machine: got '$got', want '$want'"; return 1; }
    done <<'ROWS'
AD5X|FlashForge AD5X
Creator5|FlashForge Creator 5
Creator5Pro|FlashForge Creator 5 Pro
-|FlashForge AD5X
ROWS
}

@test "ZMOD: an install outside the chroot is refused, naming the board" {
    _setup_zmod_ad5x_sandbox
    [ -n "$HOST_MOD_CHROOT" ] || fail "probe did not find the zmod chroot"
    # setup() silences the log_* stubs; make the refusal message assertable.
    log_error() { echo "ERROR: $*"; }
    echo "MACHINE=Creator5" > "$BATS_TEST_TMPDIR/app_startup.sh"
    export HELIX_FF_MACHINE_FILE="$BATS_TEST_TMPDIR/app_startup.sh"

    run mod_check_chroot_context

    [ "$status" -ne 0 ]
    [[ "$output" == *"FlashForge Creator 5 manual installs must run inside the ZMOD chroot"* ]] \
        || fail "refusal names the wrong board: $output"
}

# AD5X Forge-X (mod-probed) detection tests
#
# A Forge-X AD5X carries none of the stock markers: no /ZMOD, no /usr/prog.
# The host profile's probe (env-overridable candidate roots, same convention
# as test_host_profile_guard.bats) is the evidence there, so these tests run
# the REAL detect_platform / detect_mod_flavor / mod_check_chroot_context
# against a sandboxed rig-shaped tree rather than mirroring their logic.

# Sandbox a Forge-X AD5X the way the rig looks from the host side: the mod's
# git tree plus the forge-x chroot, nothing else.
_setup_forgex_ad5x_sandbox() {
    install_gnu_stat_shim
    SANDBOX="$BATS_TEST_TMPDIR/forgex-root"
    mkdir -p "$SANDBOX/usr/data/config/mod/.shell" \
             "$SANDBOX/usr/data/.mod/.forge-x/usr/bin"
    touch "$SANDBOX/usr/data/config/mod/.shell/platform.sh"
    export HELIX_MOD_TREE_CANDIDATES="$SANDBOX/usr/data/config/mod"
    export HELIX_MOD_CHROOT_CANDIDATES="$SANDBOX/usr/data/.mod/.forge-x"
    unset _HELIX_HOST_PROFILE_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    host_profile_probe
}

# Sandbox a Z-Mod AD5X: chroot only, no forge-x tree, no /ZMOD (an absolute
# path the sandbox cannot fake — the probed chroot stands in for it).
_setup_zmod_ad5x_sandbox() {
    install_gnu_stat_shim
    SANDBOX="$BATS_TEST_TMPDIR/zmod-root"
    mkdir -p "$SANDBOX/usr/data/.mod/.zmod/usr/bin"
    export HELIX_MOD_TREE_CANDIDATES="$SANDBOX/no/mod/tree"
    export HELIX_MOD_CHROOT_CANDIDATES="$SANDBOX/usr/data/.mod/.zmod"
    unset _HELIX_HOST_PROFILE_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    host_profile_probe
}

@test "AD5X Forge-X: probe evidence alone returns ad5x from detect_platform" {
    _setup_forgex_ad5x_sandbox
    [ -n "$HOST_MOD_ROOT" ] || fail "probe did not find the sandbox tree"
    mock_command "uname" "mips"
    run detect_platform
    [ "$status" -eq 0 ]
    [ "$output" = "ad5x" ]
}

@test "AD5X Forge-X: detect_mod_flavor returns forge_x from the probed tree" {
    _setup_forgex_ad5x_sandbox
    run detect_mod_flavor
    [ "$status" -eq 0 ]
    [ "$output" = "forge_x" ]
}

@test "AD5X Forge-X: mod_check_chroot_context passes (host-side install is the Forge-X design)" {
    _setup_forgex_ad5x_sandbox
    [ "$HOST_CHROOT_STATE" = "outside:$SANDBOX/usr/data/.mod/.forge-x" ] \
        || fail "probe did not see the forge-x chroot: $HOST_CHROOT_STATE"
    run mod_check_chroot_context
    [ "$status" -eq 0 ]
}

@test "AD5X Forge-X: the ad5x_check_chroot_context compat wrapper still answers" {
    _setup_forgex_ad5x_sandbox
    run ad5x_check_chroot_context
    [ "$status" -eq 0 ]
}

# Mod-host install root
#
# On a probed mod host the install IS the mod's payload tree: the mod owns the
# service and its OTA, so the per-platform roots (/srv on a stock AD5X) are
# not where a standalone install may write. A plain run is then refused by
# the mod-owned guard in validate_install_dir -- only --mod-payload, whose
# contract is an in-place update of that tree, proceeds.

@test "mod host: set_install_paths targets the mod's payload root unless the user picks one" {
    _setup_forgex_ad5x_sandbox
    detect_tmp_dir() { TMP_DIR="/tmp/helixscreen-install"; }
    local mod="$SANDBOX/usr/data/config/mod_data/helixscreen" mine="$SANDBOX/usr/data/helixscreen"
    local name payload user want got
    while IFS='|' read -r name payload user want; do
        got=$(
            HELIX_MOD_PAYLOAD="$payload"
            [ -z "$user" ] || { INSTALL_DIR="$user"; _USER_INSTALL_DIR="$user"; }
            set_install_paths "ad5x" "forge_x" >/dev/null
            echo "$INSTALL_DIR"
        )
        [ "$got" = "$want" ] || { echo "row: $name: got '$got', want '$want'"; return 1; }
    done <<ROWS
payload run|1||$mod
plain run|||$mod
user choice|1|$mine|$mine
ROWS
}

# Source code regression tests

# AD5M ZMOD firmware detection tests

@test "AD5M: set_install_paths points the state root at the dot-prefixed name" {
    detect_tmp_dir() { TMP_DIR="/tmp/helixscreen-install"; }

    set_install_paths "ad5m" "forge_x"

    # /data is the gcodes root (symlinked whole by the vendor), so the state
    # root is dot-prefixed to stay out of the print-file picker, and the
    # plain-named root is declared superseded + stale for the migration.
    [ "$STATE_ROOT" = "/data/.helixscreen" ]
    [ "$PREVIOUS_STATE_ROOT" = "/data/helixscreen" ]
    [ "$STALE_CACHE_DIRS" = "/data/helixscreen/cache" ]
}

@test "AD5M gcodes sweep removes leftover release archives and install log" {
    local root="$BATS_TEST_TMPDIR/data"
    mkdir -p "$root"
    touch "$root/helixscreen-ad5m-v0.99.118.tar.gz" \
          "$root/helixscreen-ad5m-v1.0.0.zip" \
          "$root/helixscreen-update.tar.gz.install.log" \
          "$root/printer.gcode"

    AD5M_GCODES_ROOT="$root" cleanup_ad5m_gcodes_root

    [ ! -e "$root/helixscreen-ad5m-v0.99.118.tar.gz" ]
    [ ! -e "$root/helixscreen-ad5m-v1.0.0.zip" ]
    [ ! -e "$root/helixscreen-update.tar.gz.install.log" ]
    # Only our names; the operator's files are the picker's real content.
    [ -e "$root/printer.gcode" ]
}

@test "AD5M gcodes sweep never removes the archive this run installs from" {
    local root="$BATS_TEST_TMPDIR/data"
    mkdir -p "$root"
    touch "$root/helixscreen-ad5m-v1.0.0.tar.gz" "$root/helixscreen-ad5m-v0.99.118.tar.gz"

    local_tarball="$root/helixscreen-ad5m-v1.0.0.tar.gz"
    AD5M_GCODES_ROOT="$root" cleanup_ad5m_gcodes_root

    [ -e "$local_tarball" ]
    [ ! -e "$root/helixscreen-ad5m-v0.99.118.tar.gz" ]
}

@test "AD5M gcodes sweep removes hx-clean only in its exact known shape" {
    local root="$BATS_TEST_TMPDIR/data"
    mkdir -p "$root/hx-clean/helixscreen"
    touch "$root/hx-clean/helixscreen/marker"

    AD5M_GCODES_ROOT="$root" cleanup_ad5m_gcodes_root
    [ ! -d "$root/hx-clean" ]

    # Anything more than our own subtree is the operator's; it survives.
    mkdir -p "$root/hx-clean/helixscreen" "$root/hx-clean/keepme"
    touch "$root/hx-clean/keepme/file"
    AD5M_GCODES_ROOT="$root" cleanup_ad5m_gcodes_root
    [ -d "$root/hx-clean" ]
    [ -e "$root/hx-clean/keepme/file" ]
}

# One mod-flavor detector, called for ad5x too

# Creality K2 platform detection tests

# Snapmaker U1 platform detection tests

# Artillery M1 detection must NOT collide with QIDI Q2 (#1027).
# The M1 fingerprint is algo_app.service (Artillery's proprietary AI service).
# makerbase-client.services is the generic MKS-board LCD client shipped by
# other MakerBase-class SBCs too (QIDI Q2: hostname linaro-alip, user mks),
# so it must NOT be treated as a standalone M1 marker.

# #1027 reopened: algo_app.service is NOT exclusive to the M1 — the QIDI Q2
# ships it too (field-confirmed: algo_app present, makerbase-client absent on a
# Q2). So M1 detection must be vetoed by the QIDI-class fingerprint (hostname
# linaro-alip + /home/mks) or the Q2 is still misdetected as m1.

# Run _is_qidi_class_sbc against a fake root holding one hostname and a Klipper home.
qidi_class_for() {
    local hostname="$1" home_user="${2:-}"
    local root="$BATS_TEST_TMPDIR/qidi_root" patched="$BATS_TEST_TMPDIR/platform_qidi.sh"
    rm -rf "$root"
    mkdir -p "$root/etc" "$root/home"
    [ -z "$hostname" ] || echo "$hostname" > "$root/etc/hostname"
    [ -z "$home_user" ] || mkdir -p "$root/home/$home_user"
    sed -e "s|/etc/hostname|$root/etc/hostname|g" -e "s|/home/|$root/home/|g" \
        "$WORKTREE_ROOT/scripts/lib/installer/platform.sh" > "$patched"
    run sh -c 'unset _HELIX_PLATFORM_SOURCED; . "$1"; _is_qidi_class_sbc' sh "$patched"
}

@test "_is_qidi_class_sbc recognizes the Plus 5 hostname qidi-plus5 with the qidi home" {
    qidi_class_for "qidi-plus5" "qidi"
    [ "$status" -eq 0 ]
}

@test "_is_qidi_class_sbc still recognizes linaro-alip, and rejects a hostname that is no QIDI board" {
    qidi_class_for "linaro-alip" "mks"
    [ "$status" -eq 0 ]
    qidi_class_for "artillery-m1" "mks"
    [ "$status" -ne 0 ]
}

@test "_is_qidi_class_sbc needs a Klipper home as well as the hostname" {
    qidi_class_for "qidi-plus5" ""
    [ "$status" -ne 0 ]
}

# get_download_platform() — maps platforms without dedicated release artifacts
# to a donor platform whose binary is ABI-compatible. Regression coverage for
# prestonbrown/helixscreen#970 + #971 (Artillery M1 had no helixscreen-m1.zip,
# so installer/updater hit 404s on every URL candidate).

@test "get_download_platform names the released asset for each platform" {
    local platform bits want got
    while IFS='|' read -r platform bits want; do
        if [ "$bits" = - ]; then mock_command_fail "getconf"; else mock_command "getconf" "$bits"; fi
        got=$(get_download_platform "$platform")
        [ "$got" = "$want" ] || { echo "row: $platform $bits: got '$got', want '$want'"; return 1; }
    done <<'ROWS'
pi|64|pi
pi32|32|pi32
ad5m|32|ad5m
k1|32|k1
ad5x|32|ad5x
k2|32|k2
snapmaker-u1|64|snapmaker-u1
m1|64|pi
m1|32|pi32
m1|-|pi
ROWS
}

@test "m1 self-updates from a pi asset" {
    local asset
    asset=$(helix_self_update_asset m1)
    [ "$asset" = "helixscreen-pi.zip" ] || [ "$asset" = "helixscreen-pi32.zip" ]
}

# platform_hint: what an in-app update names for a host detection cannot

@test "app platform: the running app's pi build is taken on aarch64" {
    unset HELIX_SELF_UPDATE
    HELIX_APP_PLATFORM=pi run platform_hint aarch64
    [ "$status" -eq 0 ]
    [ "$output" = "pi the running HelixScreen" ]
}

@test "app platform: the running app's pi32 build is taken on armv7l and on aarch64" {
    unset HELIX_SELF_UPDATE
    HELIX_APP_PLATFORM=pi32 run platform_hint armv7l
    [ "$output" = "pi32 the running HelixScreen" ]
    HELIX_APP_PLATFORM=pi32 run platform_hint aarch64
    [ "$output" = "pi32 the running HelixScreen" ]
}

@test "app platform: no hint and no self-update gives no answer" {
    unset HELIX_APP_PLATFORM HELIX_SELF_UPDATE
    local_tarball=""
    run platform_hint aarch64
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "app platform: a key that is not a generic host build, or not for this CPU, is refused" {
    unset HELIX_SELF_UPDATE
    for hint in ad5m armv7 mips k1 cc1 snapmaker-u1 bogus "pi;rm"; do
        HELIX_APP_PLATFORM="$hint" run platform_hint aarch64
        [ "$output" = "- the running HelixScreen names $hint, which this installer does not install on aarch64" ] ||
            fail "hint $hint gave $output"
    done
    HELIX_APP_PLATFORM=pi run platform_hint armv7l
    [ "${output%% *}" = "-" ]
    HELIX_APP_PLATFORM=x86 run platform_hint aarch64
    [ "${output%% *}" = "-" ]
}
