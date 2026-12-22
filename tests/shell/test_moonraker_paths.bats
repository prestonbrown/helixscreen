#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for moonraker.conf path detection
# Tests find_moonraker_conf() with and without KLIPPER_HOME

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Reset globals
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    INSTALL_DIR="/opt/helixscreen"
    SUDO=""

    # common.sh supplies klipper_config_dir() and file_sudo(), which
    # find_moonraker_conf() and ensure_moonraker_asvc() call. host_profile.sh
    # rides along in the bundle's module order and carries the mod-ownership
    # guard find_moonraker_conf() consults. The bundled installer always
    # sources all three ahead of moonraker.sh.
    unset _HELIX_MOONRAKER_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    # helix_print_conf.sh: the running-Moonraker probes find_moonraker_conf asks.
    unset _HELIX_PRINT_CONF_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"
    # common.sh defines the real log_* (stderr); restore helpers.bash's stubs.
    load helpers

    # No Moonraker runs unless a test fakes one; otherwise the probe would read
    # whatever Moonraker runs on the machine running the suite.
    export HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc"
    mkdir -p "$HELIX_PROC_ROOT"
}

# Fake a running Moonraker under HELIX_PROC_ROOT with the given arguments
# after moonraker.py.
# Args: $1 = pid, $2.. = Moonraker's own arguments
fake_running_moonraker() {
    local pid="$1"
    shift
    mkdir -p "$HELIX_PROC_ROOT/$pid"
    printf '%s\0' /usr/share/moonraker-env/bin/python /usr/share/moonraker/moonraker.py "$@" \
        > "$HELIX_PROC_ROOT/$pid/cmdline"
}

# A Creality K2: procd starts Moonraker with -c /usr/share/moonraker/moonraker.conf,
# and KLIPPER_HOME=/mnt/UDISK names a printer_data/config holding no moonraker.conf.
# Sets K2_CONF to the conf Moonraker loads.
setup_k2_layout() {
    local root="$BATS_TEST_TMPDIR/k2"
    mkdir -p "$root/usr/share/moonraker" "$root/mnt/UDISK/printer_data/config"
    printf '[server]\nport: 7125\n' > "$root/usr/share/moonraker/moonraker.conf"
    fake_running_moonraker 28594 -c "$root/usr/share/moonraker/moonraker.conf" \
        -l "$root/mnt/UDISK/printer_data/logs/moonraker.log"
    KLIPPER_HOME="$root/mnt/UDISK"
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    K2_CONF="$root/usr/share/moonraker/moonraker.conf"
}

# --- The conf the running Moonraker loads ---

@test "K2: finds the moonraker.conf Moonraker's -c names outside printer_data" {
    setup_k2_layout

    result=$(find_moonraker_conf)
    [ "$result" = "$K2_CONF" ] || fail "got '$result'"
}

# CONF is a real file, DATA/config/moonraker.conf is its datapath; the static
# list holds one more. A relative -c is Moonraker's cwd, never ours.
@test "running Moonraker: its command line names the conf, else the static list" {
    local conf="$BATS_TEST_TMPDIR/etc/mr.conf" data="$BATS_TEST_TMPDIR/srv/printer_data"
    local static="$BATS_TEST_TMPDIR/static/moonraker.conf" missing="$BATS_TEST_TMPDIR/missing/moonraker.conf"
    mkdir -p "$(dirname "$conf")" "$data/config" "$(dirname "$static")" "$BATS_TEST_TMPDIR/cwd/rel"
    : > "$conf"; : > "$data/config/moonraker.conf"; : > "$static"; : > "$BATS_TEST_TMPDIR/cwd/rel/moonraker.conf"
    MOONRAKER_CONF_PATHS="$static"
    cd "$BATS_TEST_TMPDIR/cwd"
    local dconf="$data/config/moonraker.conf" name args want got
    while IFS='|' read -r name args want; do
        args=${args//CONF/$conf}; args=${args//DATA/$data}; args=${args//GONE/$missing}
        fake_running_moonraker 10 $args
        got=$(find_moonraker_conf)
        [ "$got" = "${!want}" ] || { echo "row: $name: '$got'"; return 1; }
    done <<'ROWS'
--configfile PATH|--configfile CONF|conf
--configfile=PATH|--configfile=CONF|conf
--config PATH|--config CONF|conf
joined -cPATH|-cCONF|conf
-d alone|-d DATA|dconf
-c missing|-c GONE|static
-c missing, -d good|-c GONE -d DATA|dconf
relative -c|-c rel/moonraker.conf|static
ROWS
}

@test "running Moonraker: a -c inside its chroot is read through the chroot" {
    local chroot="$BATS_TEST_TMPDIR/data/.mod/.forge-x"
    mkdir -p "$chroot/etc/moonraker"
    : > "$chroot/etc/moonraker/moonraker.conf"
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    fake_running_moonraker 10 -c /etc/moonraker/moonraker.conf
    ln -s "$chroot" "$HELIX_PROC_ROOT/10/root"

    [ "$(find_moonraker_conf)" = "$chroot/etc/moonraker/moonraker.conf" ]
}

@test "running Moonraker: a mod-owned running conf is never returned" {
    local mod="$BATS_TEST_TMPDIR/modhost/config/mod"
    mkdir -p "$mod"
    : > "$mod/moonraker.conf"
    HOST_MOD_ROOT="$mod"
    HOST_MOONRAKER_USER_CONF=""
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    fake_running_moonraker 10 -c "$mod/moonraker.conf"

    result=$(find_moonraker_conf)
    [ -z "$result" ] || fail "got '$result'"
}

@test "running Moonraker: two instances leave the decision to the static lookup" {
    local one="$BATS_TEST_TMPDIR/home/pi/printer_1_data" two="$BATS_TEST_TMPDIR/home/pi/printer_2_data"
    mkdir -p "$one/config" "$two/config"
    : > "$one/config/moonraker.conf"
    : > "$two/config/moonraker.conf"
    local static="$BATS_TEST_TMPDIR/static/moonraker.conf"
    mkdir -p "$(dirname "$static")"
    : > "$static"
    MOONRAKER_CONF_PATHS="$static"
    fake_running_moonraker 1000 -d "$one"
    fake_running_moonraker 999 -d "$two"

    [ "$(find_moonraker_conf)" = "$static" ] || fail "got '$(find_moonraker_conf)'"
    [ -z "$(running_moonraker_conf)" ]
}

@test "running Moonraker: the platform's own config dir still wins over its -c" {
    local home="$BATS_TEST_TMPDIR/home/pi"
    mkdir -p "$home/printer_data/config"
    : > "$home/printer_data/config/moonraker.conf"
    KLIPPER_HOME="$home"
    local other="$BATS_TEST_TMPDIR/elsewhere/moonraker.conf"
    mkdir -p "$(dirname "$other")"
    : > "$other"
    fake_running_moonraker 10 -c "$other"

    [ "$(find_moonraker_conf)" = "$home/printer_data/config/moonraker.conf" ]
}

@test "static paths cover every known layout, with the Creality K2 conf last" {
    local path
    for path in /home/biqu/ /home/pi/ /home/mks/ /home/qidi/ \
        /opt/config/printer_data/config/moonraker.conf \
        /usr/data/config/printer_data/config/moonraker.conf /etc/klipper/config/moonraker.conf; do
        echo "$MOONRAKER_CONF_PATHS" | grep -q -- "$path" || { echo "row: $path: missing"; return 1; }
    done
    [ "$(echo "$MOONRAKER_CONF_PATHS" | grep '^/' | tail -n 1)" = "/usr/share/moonraker/moonraker.conf" ]
}

# --- Dynamic detection (KLIPPER_HOME set) ---

@test "find_moonraker_conf: KLIPPER_HOME wins over the static list, which serves once it is gone" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/biqu"
    local own="$KLIPPER_HOME/printer_data/config/moonraker.conf" static="$BATS_TEST_TMPDIR/static/moonraker.conf"
    mkdir -p "$(dirname "$own")" "$(dirname "$static")"
    touch "$own" "$static"
    MOONRAKER_CONF_PATHS="$static"
    [ "$(find_moonraker_conf)" = "$own" ]
    rm "$own"
    [ "$(find_moonraker_conf)" = "$static" ]
}

# --- Static fallback paths ---

# --- COSMOS / CC1: no printer_data anywhere on the device ---

@test "klipper_config_dir: KLIPPER_CONFIG_DIR, else under KLIPPER_HOME, else empty" {
    local home dir want
    while IFS='|' read -r home dir want; do
        KLIPPER_HOME="$home" KLIPPER_CONFIG_DIR="$dir"
        [ "$(klipper_config_dir)" = "$want" ] || { echo "row: $home/$dir: '$(klipper_config_dir)'"; return 1; }
    done <<'ROWS'
/home/pi||/home/pi/printer_data/config
/root|/etc/klipper/config|/etc/klipper/config
||
ROWS
}

@test "find_moonraker_conf finds the COSMOS conf via KLIPPER_CONFIG_DIR, over KLIPPER_HOME's" {
    local cosmos="$BATS_TEST_TMPDIR/etc/klipper/config" home="$BATS_TEST_TMPDIR/root"
    mkdir -p "$cosmos/moonraker-readonly" "$home/printer_data/config"
    touch "$cosmos/moonraker.conf" "$cosmos/printer.cfg" "$cosmos/moonraker-readonly/moonraker.conf" \
        "$home/printer_data/config/moonraker.conf"
    KLIPPER_HOME="$home"
    KLIPPER_CONFIG_DIR="$cosmos"
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    [ "$(find_moonraker_conf)" = "$cosmos/moonraker.conf" ]
}

@test "only CC1 points KLIPPER_CONFIG_DIR at /etc/klipper/config, and none is left stale" {
    unset _HELIX_PLATFORM_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    load helpers
    set_install_paths cc1 >/dev/null 2>&1
    [ "$KLIPPER_CONFIG_DIR|$(klipper_config_dir)" = "/etc/klipper/config|/etc/klipper/config" ]
    set_install_paths k1 stock_klipper >/dev/null 2>&1
    [ "$KLIPPER_CONFIG_DIR|$(klipper_config_dir)" = "|/usr/data/printer_data/config" ]
}

# --- ensure_moonraker_asvc path derivation ---

@test "ensure_moonraker_asvc finds the COSMOS asvc at /etc/klipper/moonraker.asvc" {
    # Verified on a real CC1: the allowlist sits beside config/, not under it.
    local klipper="$BATS_TEST_TMPDIR/etc/klipper"
    mkdir -p "$klipper/config"
    touch "$klipper/config/moonraker.conf"
    printf 'klipper\nmoonraker\n' > "$klipper/moonraker.asvc"

    ensure_moonraker_asvc "$klipper/config/moonraker.conf"
    grep -q '^helixscreen$' "$klipper/moonraker.asvc"
    # Nothing invented inside config/
    [ ! -e "$klipper/config/moonraker.asvc" ]
}

@test "find_moonraker_conf takes the first static match, or nothing" {
    local a="$BATS_TEST_TMPDIR/first/moonraker.conf" b="$BATS_TEST_TMPDIR/second/moonraker.conf"
    MOONRAKER_CONF_PATHS="$a $b"
    [ -z "$(find_moonraker_conf)" ]
    mkdir -p "$(dirname "$a")" "$(dirname "$b")"
    touch "$a" "$b"
    [ "$(find_moonraker_conf)" = "$a" ]
}

# --- No match ---

# --- Mod hosts: the mod's own moonraker.conf is never ours to edit ----------
#
# On a Forge-X/Z-Mod host the mod's moonraker.conf is a git-tracked file in
# the mod's repo: writing our stanza there dirties their checkout and their
# OTA (git clean in Moonraker's git_repo flow) drops it again. The sanctioned
# include point is user.moonraker.conf in the mod_data sibling, which the
# mod's conf already includes. find_moonraker_conf must return that, and must
# never return any path host_path_is_mod_owned accepts -- including a conf at
# a plain location symlinked INTO the mod tree.

@test "mod host: discovery falls past a mod-owned conf to a plain one" {
    # Same shape as above, but a legitimate conf also exists: skipping the
    # mod-owned candidate must not lose the real one.
    SANDBOX="$BATS_TEST_TMPDIR/mixedhost"
    mkdir -p "$SANDBOX/config/mod" "$SANDBOX/plain/config" "$SANDBOX/real/config"
    touch "$SANDBOX/config/mod/moonraker.conf" "$SANDBOX/real/config/moonraker.conf"
    ln -s "$SANDBOX/config/mod/moonraker.conf" "$SANDBOX/plain/config/moonraker.conf"

    HOST_MOD_ROOT="$SANDBOX/config/mod"
    HOST_MOONRAKER_USER_CONF=""
    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="$SANDBOX/plain/config/moonraker.conf $SANDBOX/real/config/moonraker.conf"

    result=$(find_moonraker_conf)
    [ "$result" = "$SANDBOX/real/config/moonraker.conf" ] || fail "returned '$result'"
}

@test "mod host: the user conf wins over a KLIPPER_HOME-derived conf" {
    # The dynamic probe runs before the static list; on a mod host even that
    # must not beat the user conf.
    SANDBOX="$BATS_TEST_TMPDIR/dynamichost"
    mkdir -p "$SANDBOX/config/mod" "$SANDBOX/config/mod_data" "$SANDBOX/home/root/printer_data/config"
    touch "$SANDBOX/config/mod/moonraker.conf" "$SANDBOX/home/root/printer_data/config/moonraker.conf"

    HOST_MOD_ROOT="$SANDBOX/config/mod"
    HOST_MOONRAKER_USER_CONF="$SANDBOX/config/mod_data/user.moonraker.conf"
    KLIPPER_HOME="$SANDBOX/home/root"
    MOONRAKER_CONF_PATHS="$SANDBOX/config/mod/moonraker.conf"

    result=$(find_moonraker_conf)
    [ "$result" = "$HOST_MOONRAKER_USER_CONF" ] || fail "returned '$result'"
}

# --- Z-Mod on the AD5X: the user conf the mod's own conf includes -----------
#
# Z-Mod's moonraker.conf lives in its git tree (/usr/data/zmod/zmod) and is
# linked into the config dir; its first line says to edit
# mod_data/user.moonraker.conf instead, which it includes relative to the
# config dir. The probe sets no HOST_MOONRAKER_USER_CONF there, so the answer
# comes from that include line, resolved beside the link as Moonraker does.

# Sets ZMOD_TREE, ZMOD_CONF_DIR (the config dir as Moonraker is given it) and
# ZMOD_USER_CONF. Args: $1 = the include line Z-Mod's conf ends with
setup_zmod_layout() {
    local root="$BATS_TEST_TMPDIR/zmod"
    ZMOD_TREE="$root/usr/data/zmod/zmod"
    ZMOD_CONF_DIR="$root/root/printer_data/config"
    ZMOD_USER_CONF="$ZMOD_CONF_DIR/mod_data/user.moonraker.conf"
    mkdir -p "$ZMOD_TREE" "$ZMOD_CONF_DIR/mod_data"
    printf '# Do not edit this file. All edits should be made to mod_data/user.moonraker.conf\n[server]\nport: 7125\n\n%s\n' \
        "${1:-[include mod_data/user.moonraker.conf]}" > "$ZMOD_TREE/moonraker.conf"
    printf '[authorization]\n' > "$ZMOD_USER_CONF"
    ln -s "$ZMOD_TREE/moonraker.conf" "$ZMOD_CONF_DIR/moonraker.conf"
    HOST_MOD_ROOT=""
    HOST_ZMOD_ROOT="$ZMOD_TREE"
    HOST_MOONRAKER_USER_CONF=""
    KLIPPER_HOME="$root/root"
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
}

@test "Z-Mod AD5X: the include resolves beside the link, not inside the mod's tree" {
    setup_zmod_layout
    # A same-named file inside the tree must not win: Moonraker resolves the
    # include against the directory of the conf as it was given.
    mkdir -p "$ZMOD_TREE/mod_data"
    : > "$ZMOD_TREE/mod_data/user.moonraker.conf"

    result=$(find_moonraker_conf)
    [ "$result" = "$ZMOD_USER_CONF" ] || fail "returned '$result'"
}

@test "Z-Mod AD5X: the running Moonraker's conf leads to the same user conf" {
    setup_zmod_layout
    KLIPPER_HOME=""
    fake_running_moonraker 10 -d "$(dirname "$ZMOD_CONF_DIR")"

    result=$(find_moonraker_conf)
    [ "$result" = "$ZMOD_USER_CONF" ] || fail "returned '$result'"
}

@test "Z-Mod AD5X: a user include inside the mod's tree is never returned" {
    setup_zmod_layout "[include $BATS_TEST_TMPDIR/zmod/usr/data/zmod/zmod/user.moonraker.conf]"
    : > "$ZMOD_TREE/user.moonraker.conf"

    result=$(find_moonraker_conf)
    [ -z "$result" ] || fail "returned the mod-owned include: '$result'"
}

@test "Z-Mod AD5X: the mod's conf is found as the one including the user conf" {
    setup_zmod_layout

    [ "$(mod_conf_including_user_conf "$ZMOD_USER_CONF")" = "$ZMOD_CONF_DIR/moonraker.conf" ]
    [ -z "$(mod_conf_including_user_conf "$BATS_TEST_TMPDIR/elsewhere.conf")" ]
}

# --- generate_update_manager_config (type: web) ---

# --- has_old_git_repo_section ---

@test "has_old_git_repo_section matches only our section of type git_repo" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf" name type want
    while IFS='|' read -r name type want; do
        printf '[server]\nhost: 0.0.0.0\n[update_manager %s]\ntype: %s\nchannel: stable\n' "$name" "$type" > "$conf"
        [ "$(has_old_git_repo_section "$conf" && echo old || echo not)" = "$want" ] ||
            { echo "row: $name $type: not $want"; return 1; }
    done <<'ROWS'
helixscreen|git_repo|old
helixscreen|zip|not
mainsail|web|not
ROWS
}
