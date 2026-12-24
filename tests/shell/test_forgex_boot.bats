#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# ForgeX boot coordination: the hooks-ad5m-forgex.sh boot wait, splash, netd and
# WiFi handling, the logged wrapper, the Feather promo and which hooks deploy.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOKS="$WORKTREE_ROOT/assets/config/platform/hooks-ad5m-forgex.sh"

setup() {
    load helpers
}

# The wiring the behavior cases below rely on.
@test "the init script and ForgeX hooks call the boot wait, splash guard, flag and netd restore" {
    local init="$WORKTREE_ROOT/config/helixscreen.init" services boot
    services=$(grep -n 'platform_wait_for_services' "$init" | head -1 | cut -d: -f1)
    boot=$(grep -n 'platform_wait_for_boot_complete' "$init" | tail -1 | cut -d: -f1)
    [ "$boot" -gt "$services" ]
    grep -qE 'HELIX_NO_SPLASH:-0.*!=.*"1"' "$init"
    local fn word
    for fn in pre_start:helixscreen_active post_stop:helixscreen_active pre_start:platform_start_netd; do
        word=${fn#*:} fn=${fn%:*}
        awk "/^platform_$fn\\(\\)/,/^}/" "$HOOKS" | grep -q "$word" || fail "platform_$fn lacks $word"
    done
}

@test "boot wait: returns at once without S99root, returns when it exits, gives up when it hangs" {
    local hook="$BATS_TEST_TMPDIR/hooks.sh" s99root="$BATS_TEST_TMPDIR/S99root"
    sed "s|/opt/config/mod/.root/S99root|$s99root|" "$HOOKS" > "$hook"
    . "$hook"
    sleep() { :; }
    local present running rc says
    while IFS='|' read -r present running rc says; do
        rm -f "$s99root"
        [ -z "$present" ] || touch "$s99root"
        eval "ps() { [ '$running' != yes ] || echo '123 root sh $s99root'; }"
        run platform_wait_for_boot_complete
        [ "$status" -eq "$rc" ] && [[ "$output" == *"$says"* ]] && { [ -n "$says" ] || [ -z "$output" ]; } ||
            fail "present=$present running=$running: $status $output"
    done <<'EOF'
|yes|0|
yes|no|0|ForgeX boot complete after 0s
yes|yes|1|still running after 60s, starting anyway
EOF
}

@test "logged wrapper: strips the screen arguments only while HelixScreen is active" {
    SUDO=""
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/forgex.sh"
    HOST_MOD_ROOT="$BATS_TEST_TMPDIR/mod"
    local bin="$HOST_MOD_ROOT/.bin/exec" flag="$BATS_TEST_TMPDIR/active"
    mkdir -p "$bin"
    printf '#!/bin/sh\nfor a in "$@"; do echo "[$a]"; done\n' > "$bin/logged"
    chmod +x "$bin/logged"
    install_forgex_logged_wrapper
    # The wrapper names its in-chroot paths; point them at the sandbox.
    sed "s|/opt/config/mod|$HOST_MOD_ROOT|g; s|/tmp/helixscreen_active|$flag|" \
        "$bin/logged-wrapper" > "$BATS_TEST_TMPDIR/wrapper"

    run sh "$BATS_TEST_TMPDIR/wrapper" --send-to-screen "two words" --screen-level 3 keep
    [ "$output" = "$(printf '[%s]\n' --send-to-screen 'two words' --screen-level 3 keep)" ] || fail "inactive: $output"

    touch "$flag"
    run sh "$BATS_TEST_TMPDIR/wrapper" "a  b" --send-to-screen --screen-level 3 --screen-queue q --screen-no-followup "*" last
    [ "$output" = "$(printf '[%s]\n' "a  b" "*" last)" ] || fail "active: $output"
}

# ForgeX's splash daemon owns the framebuffer until S99root stops it.
@test "splash: HelixScreen's is suppressed only beside ForgeX's splash daemon, and an override wins" {
    export FORGEX_SPLASH_BIN="$BATS_TEST_TMPDIR/splash"
    local daemon override want got
    while IFS='|' read -r daemon override want; do
        rm -f "$FORGEX_SPLASH_BIN"
        [ -z "$daemon" ] || { : > "$FORGEX_SPLASH_BIN"; chmod +x "$FORGEX_SPLASH_BIN"; }
        got=$(unset HELIX_NO_SPLASH; [ -z "$override" ] || export HELIX_NO_SPLASH="$override"
            . "$HOOKS" >/dev/null; echo "$HELIX_NO_SPLASH")
        [ "$got" = "$want" ] || fail "daemon=$daemon override=$override: $got"
    done <<'EOF'
daemon||1
||0
daemon|0|0
EOF
}

# Seeding show_feather_promo=0 at install time suppresses ForgeX's prompt to
# switch the display away from HelixScreen.

# Columns: the offer ships, variables.cfg before, exit status, variables.cfg
# after ("-" is no file). "\n" separates lines.
promo_env() {
    export FORGEX_VAR_FILE="$BATS_TEST_TMPDIR/variables.cfg"
    export FORGEX_OFFER_CFG="$BATS_TEST_TMPDIR/display_offer.cfg"
    SUDO=""
    . "$WORKTREE_ROOT/scripts/lib/installer/forgex.sh"
}

@test "feather promo: the value is set to 0 only where ForgeX offers Feather" {
    promo_env
    local offer before rc after
    while IFS='|' read -r offer before rc after; do
        rm -f "$FORGEX_OFFER_CFG" "$FORGEX_VAR_FILE"
        [ -z "$offer" ] || touch "$FORGEX_OFFER_CFG"
        [ "$before" = - ] || printf "$before" > "$FORGEX_VAR_FILE"
        run dismiss_forgex_feather_promo
        [ "$status" -eq "$rc" ] || fail "offer=$offer '$before': exit $status"
        if [ "$after" = - ]; then
            [ ! -e "$FORGEX_VAR_FILE" ] || fail "'$before': created variables.cfg"
        else
            cmp -s <(printf "$after") "$FORGEX_VAR_FILE" || fail "offer=$offer '$before': $(cat "$FORGEX_VAR_FILE")"
        fi
    done <<'EOF'
offer|[Variables]\ndisplay = 'GUPPY'\nshow_feather_promo = 1\n|0|[Variables]\ndisplay = 'GUPPY'\nshow_feather_promo = 0\n
offer|[Variables]\ndisplay = 'GUPPY'\n|0|[Variables]\nshow_feather_promo = 0\ndisplay = 'GUPPY'\n
offer|[Variables]\nshow_feather_promo = 0\n|0|[Variables]\nshow_feather_promo = 0\n
|[Variables]\ndisplay = 'GUPPY'\n|0|[Variables]\ndisplay = 'GUPPY'\n
offer|-|1|-
EOF
}

# netd (ForgeX 1.4.2+) owns the radio; anything our S90 hooks start on it
# survives as a stray process.
@test "wpa_supplicant starts only when netd does not own the radio" {
    export FORGEX_NETD_BIN="$BATS_TEST_TMPDIR/netd"
    export FORGEX_NET_SYSFS="$BATS_TEST_TMPDIR/net"
    export FORGEX_WPA_BIN="$BATS_TEST_TMPDIR/wpa_supplicant"
    export FORGEX_WPA_CONF="$BATS_TEST_TMPDIR/wpa_supplicant.conf"
    mkdir -p "$FORGEX_NET_SYSFS/wlan0"
    printf '#!/bin/sh\necho FAKE_WPA_RAN\n' > "$FORGEX_WPA_BIN"
    chmod +x "$FORGEX_WPA_BIN"
    touch "$FORGEX_WPA_CONF"
    . "$HOOKS"

    run platform_start_wpa_supplicant
    [ "$status" -eq 0 ]
    contains "Starting wpa_supplicant" "$output"
    contains "FAKE_WPA_RAN" "$output"

    printf '#!/bin/sh\n' > "$FORGEX_NETD_BIN"
    chmod +x "$FORGEX_NETD_BIN"
    run platform_start_wpa_supplicant
    [ "$status" -eq 0 ]
    lacks "Starting wpa_supplicant" "$output"
    lacks "FAKE_WPA_RAN" "$output"

    # The driver load stands down too, ahead of its interface probe.
    [ "$(sed -n '/^platform_load_wifi_driver()/,/^}/p' "$HOOKS" | sed -n '2p')" = "    if forgex_netd_owns_network; then" ]
    run platform_load_wifi_driver
    [ "$status" -eq 0 ]
    lacks "Loading WiFi driver" "$output"
}

# A Forge-X AD5X reports platform=ad5x and flavor=forge_x; the probed hook key
# breaks the tie between the two dispatch cases.

_load_install_platform_hooks() {
    # main.sh's source-time traps would swallow bats' result line.
    local main_patched="$BATS_TEST_TMPDIR/main.sh"
    sed -e "/^trap /d" \
        "$WORKTREE_ROOT/scripts/lib/installer/main.sh" > "$main_patched"
    unset _HELIX_MAIN_SOURCED _HELIX_SERVICE_SOURCED _HELIX_PLATFORM_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # shellcheck disable=SC1090
    . "$main_patched"
    load helpers
}

stage_hook_candidates() {
    INSTALL_DIR="$BATS_TEST_TMPDIR/payload/helixscreen"
    mkdir -p "$INSTALL_DIR/assets/config/platform"
    local f
    for f in hooks-ad5x-forgex.sh hooks-ad5x.sh hooks-ad5m-forgex.sh; do
        cp "$WORKTREE_ROOT/assets/config/platform/$f" \
           "$INSTALL_DIR/assets/config/platform/$f"
    done
    platform="ad5x"
    MOD_FLAVOR="forge_x"
    AD5M_FIRMWARE="forge_x"
}

# Compared by content: the deployed bytes are what runs.
@test "install_platform_hooks: the probed rig key outranks the platform and flavor" {
    _load_install_platform_hooks
    stage_hook_candidates
    local plat key want
    while IFS='|' read -r plat key want; do
        rm -rf "$INSTALL_DIR/platform"
        platform="$plat"
        HOST_PLATFORM_HOOK_KEY="$key"
        install_platform_hooks
        cmp -s "$INSTALL_DIR/assets/config/platform/$want" "$INSTALL_DIR/platform/hooks.sh" ||
            fail "$plat key='$key': did not deploy $want"
    done <<'EOF'
ad5x|ad5x-forgex|hooks-ad5x-forgex.sh
ad5x||hooks-ad5x.sh
ad5m||hooks-ad5m-forgex.sh
EOF
}

# A boot with no carrier reaches S90 with netd killed and no wlan0, so the
# wizard could configure nothing.

# Columns: netd ships, netd running, network.conf, the flags it is started with
# ("-" is not started).
@test "netd restore: starts the daemon only when it is installed but down" {
    export FORGEX_NETD_BIN="$BATS_TEST_TMPDIR/netd"
    export FORGEX_NETD_SOCK="$BATS_TEST_TMPDIR/netd.sock"
    export FORGEX_NETWORK_CONF="$BATS_TEST_TMPDIR/network.conf"
    local log="$BATS_TEST_TMPDIR/ssd.log" ships running conf want got
    mock_command_script start-stop-daemon "echo \"\$@\" >> $log"
    . "$HOOKS"
    while IFS='|' read -r ships running conf want; do
        rm -f "$log" "$FORGEX_NETD_BIN" "$FORGEX_NETWORK_CONF"
        [ -z "$ships" ] || { printf '#!/bin/sh\n' > "$FORGEX_NETD_BIN"; chmod +x "$FORGEX_NETD_BIN"; }
        [ -z "$conf" ] || printf 'mode=ETHERNET\n' > "$FORGEX_NETWORK_CONF"
        if [ -n "$running" ]; then mock_command_script pidof "echo 1234"; else mock_command_script pidof "exit 1"; fi
        platform_start_netd
        got=-
        [ ! -f "$log" ] || got=$(sed 's/^.*-- //;s/^-Sb.*--$//' "$log")
        [ "$got" = "$want" ] || fail "ships=$ships running=$running conf=$conf: '$got'"
    done <<'EOF'
ships||conf|--adopt-existing
ships|||
ships|running|conf|-
||conf|-
EOF
}
