#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# detect_k1_firmware tells three K1 setups apart: Simple AF, the Guilouz Helper
# Script and a stock Creality stack. GuppyScreen proves none of them (Simple AF
# and the Helper Script install the same paths), and only Simple AF has replaced
# the stock stack, which decides whether the installer stops S99start_app and
# installs S99creality-backend.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LIB="$WORKTREE_ROOT/scripts/lib/installer"

setup() {
    load helpers

    export MOCK_ROOT="$BATS_TEST_TMPDIR/root"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$MOCK_ROOT/usr/data" "$MOCK_ROOT/etc/init.d"

    mock_command_script "pidof" "exit 1"
    mock_command_script "sleep" "exit 0"

    redirect_into_mock_root "$LIB/platform.sh" "$BATS_TEST_TMPDIR/platform.sh"
    redirect_into_mock_root "$LIB/competing_uis.sh" "$BATS_TEST_TMPDIR/competing_uis.sh"
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_PLATFORM_SOURCED \
        _HELIX_COMPETING_UIS_SOURCED
    # shellcheck disable=SC1090
    . "$LIB/common.sh"
    . "$LIB/host_profile.sh"
    . "$BATS_TEST_TMPDIR/platform.sh"
    . "$BATS_TEST_TMPDIR/competing_uis.sh"

    kill_process_by_name() { return 1; }
    ensure_k1_ssh() { :; }
    _is_self_update() { return 1; }

    platform="k1"
    INIT_SYSTEM="sysv"
    SERVICE_NAME="helixscreen"
    PREVIOUS_UI_SCRIPT=""
}

# What the installer does for a K1 once it has the verdict: the platform's own
# install root, holding the payload's backend init script.
prepare_k1_install() {
    K1_FIRMWARE="$(detect_k1_firmware)"
    set_install_paths "k1" "$K1_FIRMWARE"
    mkdir -p "$INSTALL_DIR/config"
    printf '#!/bin/sh\nexit 0\n' > "$INSTALL_DIR/config/creality-backend.init"
    DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"
}

write_pellcorp() { mkdir -p "$MOCK_ROOT/usr/data/pellcorp"; }
write_helper_script() { mkdir -p "$MOCK_ROOT/usr/data/helper-script"; }

write_guppyscreen() {
    mkdir -p "$MOCK_ROOT/usr/data/guppyscreen"
    printf '#!/bin/sh\n' > "$MOCK_ROOT/etc/init.d/S99guppyscreen"
    chmod +x "$MOCK_ROOT/etc/init.d/S99guppyscreen"
}

write_stock_start_app() {
    printf '#!/bin/sh\n' > "$MOCK_ROOT/etc/init.d/S99start_app"
    chmod +x "$MOCK_ROOT/etc/init.d/S99start_app"
}

@test "Simple AF tree alone is simple_af" {
    write_pellcorp
    [ "$(detect_k1_firmware)" = "simple_af" ]
}

@test "Simple AF with GuppyScreen is simple_af" {
    write_pellcorp
    write_guppyscreen
    [ "$(detect_k1_firmware)" = "simple_af" ]
}

@test "Helper Script with GuppyScreen is guilouz, not simple_af" {
    write_helper_script
    write_guppyscreen
    [ "$(detect_k1_firmware)" = "guilouz" ]
}

@test "Helper Script alone is guilouz" {
    write_helper_script
    [ "$(detect_k1_firmware)" = "guilouz" ]
}

@test "GuppyScreen alone proves nothing: stock_klipper" {
    write_guppyscreen
    [ "$(detect_k1_firmware)" = "stock_klipper" ]
}

@test "a bare K1 is stock_klipper" {
    [ "$(detect_k1_firmware)" = "stock_klipper" ]
}

@test "Simple AF outranks a leftover Helper Script directory" {
    write_pellcorp
    write_helper_script
    [ "$(detect_k1_firmware)" = "simple_af" ]
}

@test "on a Helper Script printer the competing-UI loop stops GuppyScreen and the stock UI" {
    write_helper_script
    write_guppyscreen
    write_stock_start_app
    prepare_k1_install
    # No previous-UI record names either script, so only the loop can find them.
    test "${#PREVIOUS_UI_SCRIPT}" -eq 0

    run stop_competing_uis
    [ "$status" -eq 0 ]
    [ ! -x "$MOCK_ROOT/etc/init.d/S99guppyscreen" ]
    [ ! -x "$MOCK_ROOT/etc/init.d/S99start_app" ]
    grep -q "^sysv-chmod:.*S99guppyscreen" "$DISABLED_SERVICES_FILE"
    grep -q "^sysv-chmod:.*S99start_app" "$DISABLED_SERVICES_FILE"
}

@test "a Helper Script printer gets the Creality backend init script" {
    write_helper_script
    write_guppyscreen
    prepare_k1_install

    run install_k1_creality_backend
    [ "$status" -eq 0 ]
    [ -x "$MOCK_ROOT/etc/init.d/S99creality-backend" ]
    grep -q "^sysv-created:.*S99creality-backend" "$DISABLED_SERVICES_FILE"
}

@test "a Simple AF printer gets no Creality backend init script" {
    write_pellcorp
    write_guppyscreen
    prepare_k1_install

    run install_k1_creality_backend
    [ "$status" -eq 0 ]
    [ ! -e "$MOCK_ROOT/etc/init.d/S99creality-backend" ]
}
