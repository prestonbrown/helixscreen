#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The community K2 image (prestonbrown/helixscreen#2257) ships HelixScreen's
# systemd units in its root file system and marks itself with /etc/.k2_custom.
# Its root is an overlay, so a unit the installer writes to
# /etc/systemd/system lands in the upper layer and shadows the image's own.
# The stock-K2 hooks and the procd web-server carve-out assume stock firmware.
# On that image the installer installs the payload and touches none of them.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    export INIT_SYSTEM="systemd"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/mnt/UDISK/helixscreen"
    # The payload's Klipper recovery table, which the installer reads from the
    # extracted install dir.
    export HELIX_RECOVERY_LIB="$BATS_TEST_DIRNAME/../../assets/config/platform/klipper-recovery.sh"
    export SERVICE_NAME="helixscreen"
    export SUDO=""
    export KLIPPER_USER="root"
    export KLIPPER_GROUP="root"
    AD5M_FIRMWARE=""
    HOST_PLATFORM_HOOK_KEY=""
    platform="k2"

    export HELIX_K2_IMAGE_SENTINEL="$BATS_TEST_TMPDIR/etc/.k2_custom"
    mkdir -p "$(dirname "$HELIX_K2_IMAGE_SENTINEL")"

    mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/assets/config/platform"
    cp "$WORKTREE_ROOT/assets/config/platform/hooks-k2.sh" \
       "$INSTALL_DIR/assets/config/platform/hooks-k2.sh"
    printf '[Service]\nUser=@@HELIX_USER@@\n' > "$INSTALL_DIR/config/helixscreen.service"

    # Every write to /etc and every systemctl call goes through SUDO, so a
    # recorder there sees each one the service step makes.
    export SUDO_LOG="$BATS_TEST_TMPDIR/sudo.log"
    local recorder="$BATS_TEST_TMPDIR/bin/sudo_record"
    mkdir -p "$(dirname "$recorder")"
    printf '#!/bin/sh\necho "$*" >> "$SUDO_LOG"\n' > "$recorder"
    chmod +x "$recorder"

    local main_patched="$BATS_TEST_TMPDIR/main.sh"
    sed -e "/^trap /d" "$WORKTREE_ROOT/scripts/lib/installer/main.sh" > "$main_patched"
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_SERVICE_SOURCED \
          _HELIX_PLATFORM_SOURCED _HELIX_MAIN_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    # The unit directory the service module hardcodes, redirected into the
    # sandbox so the watcher staleness check reads the units set up below.
    export UNIT_DIR="$BATS_TEST_TMPDIR/etc/systemd/system"
    mkdir -p "$UNIT_DIR"
    local service_patched="$BATS_TEST_TMPDIR/service.sh"
    sed -e "s|/etc/systemd/system|$UNIT_DIR|g" \
        "$WORKTREE_ROOT/scripts/lib/installer/service.sh" > "$service_patched"
    # shellcheck disable=SC1090
    . "$service_patched"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    unset _HELIX_CAMERA_SOURCED _HELIX_RECOVERY_SOURCED _HELIX_COMPETING_UIS_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/camera.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/recovery.sh"
    # shellcheck disable=SC1090
    . "$main_patched"
    load helpers
    SUDO="$BATS_TEST_TMPDIR/bin/sudo_record"
}

on_community_image() { : > "$HELIX_K2_IMAGE_SENTINEL"; }

@test "hook key: a K2 on the community image gets no platform hooks" {
    on_community_image
    run resolve_platform_hook_key "k2"
    [ "$status" -eq 0 ]
    [ -z "$output" ] || fail "expected no hook key, got '$output'"
}

@test "hook key: a stock K2 keeps the k2 hooks" {
    run resolve_platform_hook_key "k2"
    [ "$status" -eq 0 ]
    [ "$output" = "k2" ]
}

@test "install_service: the community image's units are left alone" {
    on_community_image
    install_service "k2"
    [ ! -s "$SUDO_LOG" ] || fail "service step wrote or reloaded: $(cat "$SUDO_LOG")"
}

@test "install_service: a stock-layout systemd K2 still installs our unit" {
    install_service "k2"
    grep -q "helixscreen.service" "$SUDO_LOG" || fail "no unit install recorded"
}

@test "install_service: an in-app update on the community image leaves the watcher units alone" {
    on_community_image
    # The image's own watcher: no refresh-service-units step, which our
    # staleness check would otherwise read as an old watcher of ours.
    printf '[Path]\nPathChanged=/mnt/UDISK/helixscreen/bin/helix-screen\n' \
        > "$UNIT_DIR/helixscreen-update.path"
    printf '[Service]\nExecStartPre=/bin/sh -c "self_restart_sentinel"\nExecStart=/bin/systemctl restart helixscreen\n' \
        > "$UNIT_DIR/helixscreen-update.service"
    cp "$WORKTREE_ROOT/config/helixscreen-update.path" \
       "$WORKTREE_ROOT/config/helixscreen-update.service" "$INSTALL_DIR/config/"
    cp "$UNIT_DIR/helixscreen-update.service" "$BATS_TEST_TMPDIR/image-watcher.service"

    HELIX_SELF_UPDATE=1 install_service "k2"

    cmp -s "$BATS_TEST_TMPDIR/image-watcher.service" "$UNIT_DIR/helixscreen-update.service" \
        || fail "self-update replaced the image's watcher unit"
}

@test "install_platform_hooks: hooks from an earlier install are removed on the community image" {
    on_community_image
    mkdir -p "$INSTALL_DIR/platform"
    echo "# stale" > "$INSTALL_DIR/platform/hooks.sh"
    # The key lives in printer_data, linked into the install dir.
    export KLIPPER_CONFIG_DIR="$BATS_TEST_TMPDIR/printer_data/config"
    mkdir -p "$KLIPPER_CONFIG_DIR/helixscreen"
    echo "k2" > "$KLIPPER_CONFIG_DIR/helixscreen/.platform_hook"
    ln -s "$KLIPPER_CONFIG_DIR/helixscreen/.platform_hook" "$INSTALL_DIR/config/.platform_hook"

    install_platform_hooks

    [ ! -e "$INSTALL_DIR/platform/hooks.sh" ] || fail "stale hooks.sh left in place"
    [ ! -e "$INSTALL_DIR/config/.platform_hook" ] && [ ! -L "$INSTALL_DIR/config/.platform_hook" ] \
        || fail "recorded key link left in the install dir"
    [ ! -e "$KLIPPER_CONFIG_DIR/helixscreen/.platform_hook" ] \
        || fail "recorded key left in printer_data: a web update would redeploy the hooks"
}

@test "install_platform_hooks: a stock K2 still gets the k2 hooks" {
    install_platform_hooks
    cmp -s "$INSTALL_DIR/assets/config/platform/hooks-k2.sh" "$INSTALL_DIR/platform/hooks.sh" \
        || fail "k2 hooks not deployed"
}

@test "install_camera_k2: the community image's cameras are left alone" {
    on_community_image
    # With the payload's ustreamer present, the stock-K2 camera setup goes on
    # to stop the stock camera apps; on the image it must not get that far.
    export CALLS="$BATS_TEST_TMPDIR/calls"
    mkdir -p "$INSTALL_DIR/bin"
    printf '#!/bin/sh\nexit 0\n' > "$INSTALL_DIR/bin/ustreamer"
    chmod +x "$INSTALL_DIR/bin/ustreamer"
    mock_command_script killall 'echo "killall $*" >> "$CALLS"; exit 0'
    installer_moonraker_url() { echo "http://127.0.0.1:1"; }
    export HELIX_INITD_DIR="$BATS_TEST_TMPDIR/etc/init.d" HELIX_RCD_DIR="$BATS_TEST_TMPDIR/etc/rc.d"

    install_camera_k2 "k2"

    [ ! -s "$CALLS" ] || fail "camera step ran on the image: $(cat "$CALLS")"
}

@test "configure_local_recovery: the community image gets no K2 helper" {
    on_community_image
    install_recovery_script() { echo "installed $*" >> "$BATS_TEST_TMPDIR/recovery"; }
    find_moonraker_conf() { :; }

    configure_local_recovery "k2"

    [ ! -s "$BATS_TEST_TMPDIR/recovery" ] || fail "helper installed: $(cat "$BATS_TEST_TMPDIR/recovery")"
}

@test "configure_local_recovery: a stock K2 still gets its helper" {
    install_recovery_script() { echo "installed $*" >> "$BATS_TEST_TMPDIR/recovery"; }
    find_moonraker_conf() { :; }

    configure_local_recovery "k2"

    grep -q "installed" "$BATS_TEST_TMPDIR/recovery"
}

@test "install notices: no stock UI or stock AI notice on the community image" {
    on_community_image
    run _host_ships_a_stock_ui
    [ "$status" -ne 0 ] || fail "the image is treated as shipping a stock UI"

    log_warn() { echo "WARN $*"; }
    run print_k2_stock_ai_notice "k2"
    [ -z "$output" ] || fail "stock AI notice printed on the image: $output"
}

@test "install notices: a stock K2 still ships a stock UI and gets the AI notice" {
    run _host_ships_a_stock_ui
    [ "$status" -eq 0 ]

    log_warn() { echo "WARN $*"; }
    run print_k2_stock_ai_notice "k2"
    [ -n "$output" ]
}
