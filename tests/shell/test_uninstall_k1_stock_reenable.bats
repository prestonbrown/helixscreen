#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The uninstall contract on K1: uninstall must leave the stock boot UI
# executable (prestonbrown/helixscreen#1618). The disabled-services ledger is

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
MODULE="$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh"

setup() {
    load helpers

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"

    export MOCK_ROOT="$BATS_TEST_TMPDIR/root"
    mkdir -p "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/usr/bin"

    detect_init_system() { INIT_SYSTEM="sysv"; }
    export -f detect_init_system
    INIT_SYSTEM="sysv"
    K1_FIRMWARE="stock_klipper"
    platform="k1"
    PREVIOUS_UI_SCRIPT=""
    SERVICE_NAME="helixscreen"

    local patched="$BATS_TEST_TMPDIR/competing_uis.sh"
    sed -e "s|/etc/init.d|$MOCK_ROOT/etc/init.d|g" \
        "$MODULE" > "$patched"
    unset _HELIX_COMPETING_UIS_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$patched"

    kill_process_by_name() { return 1; }
    export -f kill_process_by_name
    ensure_k1_ssh() { :; }
    export -f ensure_k1_ssh
}

# Write a stock S99start_app with the given mode into the mock root.
write_start_app() {
    local s="$MOCK_ROOT/etc/init.d/S99start_app"
    printf '#!/bin/sh\nexit 0\n' > "$s"
    chmod "$1" "$s"
}

build_mock_k1() {
    mkdir -p "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/usr/data/printer_data/config/helixscreen" \
             "$MOCK_ROOT/usr/data/pellcorp" "$MOCK_ROOT/usr/data/helixscreen/config" \
             "$MOCK_ROOT/run"
    printf 'ID=buildroot\n' > "$MOCK_ROOT/etc/os-release"
    printf '#!/bin/sh\nexit 0\n' > "$MOCK_ROOT/etc/init.d/S99helixscreen"
    chmod +x "$MOCK_ROOT/etc/init.d/S99helixscreen"
}

# Point the payload's ledger at the printer_data real file, the shipped layout.
link_ledger_into_payload() {
    mv "$MOCK_ROOT/usr/data/helixscreen/config/.disabled_services" \
       "$MOCK_ROOT/usr/data/printer_data/config/helixscreen/.disabled_services"
    ln -s "$MOCK_ROOT/usr/data/printer_data/config/helixscreen/.disabled_services" \
          "$MOCK_ROOT/usr/data/helixscreen/config/.disabled_services"
}

run_copied_uninstaller() {
    local gen="$BATS_TEST_TMPDIR/uninstall-gen.sh"
    "$WORKTREE_ROOT/scripts/bundle-uninstaller.sh" -o "$gen" >/dev/null

    local copy_dir="$BATS_TEST_TMPDIR/uninstall-copy"
    mkdir -p "$copy_dir"
    sed -e "s|/etc/init.d|$MOCK_ROOT/etc/init.d|g" \
        -e "s|/usr/data|$MOCK_ROOT/usr/data|g" \
        -e "s|/etc/os-release|$MOCK_ROOT/etc/os-release|g" \
        -e "s|/run/systemd/system|$MOCK_ROOT/run/systemd/system|g" \
        "$gen" > "$copy_dir/uninstall.sh"

    # k1 requires root (check_permissions) and the process sweep needs pidof.
    mock_command_script "id" "echo 0"
    mock_command_script "pidof" "exit 1"

    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var/lib/helixscreen"
    export HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root/.helixscreen"
    # A TMP_DIR staged for an extract test must not reach the uninstaller:
    # its scratch-dir gate refuses a TMP_DIR without the install marker.
    run env -u TMP_DIR sh "$copy_dir/uninstall.sh" --force
}

@test "uninstaller from a copied script restores an inherited S99start_app disable the install adopted" {
    build_mock_k1
    write_start_app 644   # inherited: de-executed before this install
    [ ! -x "$MOCK_ROOT/etc/init.d/S99start_app" ]

    # The install half, against the payload the uninstaller will sweep.
    INSTALL_DIR="$MOCK_ROOT/usr/data/helixscreen"
    found_any=false
    stop_k1_stock_competing_uis
    [ -f "$INSTALL_DIR/config/.disabled_services" ]
    link_ledger_into_payload

    run_copied_uninstaller
    [ "$status" -eq 0 ]
    contains "HelixScreen has been removed" "$output"

    [ -x "$MOCK_ROOT/etc/init.d/S99start_app" ]
    [ ! -e "$MOCK_ROOT/etc/init.d/S99helixscreen" ]
    [ ! -d "$MOCK_ROOT/usr/data/helixscreen" ]
}

@test "uninstaller on a mock K1: stock UI back, plugin and updater section gone, output names what went" {
    build_mock_k1
    write_start_app 755
    # the K1 payload is mipsel
    setup_real_extract "$MOCK_ROOT/usr/data/helixscreen" 01 08
    # main.sh's order: the stop half records into a payload the extract is about to replace...
    found_any=false
    stop_k1_stock_competing_uis
    [ ! -x "$MOCK_ROOT/etc/init.d/S99start_app" ]
    run extract_release "k1"
    [ "$status" -eq 0 ]
    # ...then the post-extract K1 block re-records before setup_config_symlink.
    record_k1_stock_ui_disable
    grep -qF "sysv-chmod:$MOCK_ROOT/etc/init.d/S99start_app" "$INSTALL_DIR/config/.disabled_services"
    link_ledger_into_payload

    local conf="$MOCK_ROOT/usr/data/printer_data/config/moonraker.conf" seen="$BATS_TEST_TMPDIR/plugin-saw"
    printf '[server]\nhost: 0.0.0.0\n\n[update_manager helixscreen]\ntype: web\n' > "$conf"
    # The plugin's installer lives in the tree, so it must be called before the tree goes,
    # with the updater section already gone and the sentinel down.
    mkdir -p "$INSTALL_DIR/moonraker-plugin" "$BATS_TEST_TMPDIR/var/lib/helixscreen" "$BATS_TEST_TMPDIR/root/.helixscreen"
    printf '#!/bin/sh\n{ grep -c helixscreen "%s"; ls "%s"; } > "%s"\n' \
        "$conf" "$BATS_TEST_TMPDIR/var/lib/helixscreen/.uninstalling" "$seen" > "$INSTALL_DIR/moonraker-plugin/install.sh"
    chmod +x "$INSTALL_DIR/moonraker-plugin/install.sh"
    printf '\n[helix_print]\n' >> "$conf"
    unset HELIX_INSTALL_VERBOSE

    run_copied_uninstaller

    [ "$status" -eq 0 ]
    [ -x "$MOCK_ROOT/etc/init.d/S99start_app" ]
    [ "$(cat "$seen")" = "0
$BATS_TEST_TMPDIR/var/lib/helixscreen/.uninstalling" ] || fail "plugin step saw: $(cat "$seen" 2>&1)"
    refute_grep 'helix' "$conf"
    [ ! -e "$BATS_TEST_TMPDIR/var/lib/helixscreen" ]
    [ ! -e "$BATS_TEST_TMPDIR/root/.helixscreen" ]
    [ "$(grep -c '^HelixScreen uninstaller$' <<< "$output")" -eq 1 ] || fail "no single header: $output"
    contains "    Removed $MOCK_ROOT/usr/data/helixscreen" "$output"
    contains "    HelixScreen has been removed." "$output"
    lacks "[INFO]" "$output"
    lacks "=====" "$output"
}

# Run clean_old_installation on a K1 whose ledger lives in printer_data.
stage_clean() {
    unset _HELIX_UNINSTALL_SOURCED _HELIX_COMMON_SOURCED _HELIX_SERVICE_SOURCED
    # service.sh before uninstall.sh, the order every production entry point uses.
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
    PD_CONFIG="$BATS_TEST_TMPDIR/printer_data/config"
    PD_HELIX="$PD_CONFIG/helixscreen"
    LEDGER="sysv-chmod:$MOCK_ROOT/etc/init.d/S99start_app"
    mkdir -p "$PD_CONFIG"
    stop_service() { :; }
    host_mod_destruct_blocked() { return 1; }
    # An exported function runs without the test's locals, so it echoes the tmpdir.
    klipper_config_dir() { echo "$BATS_TEST_TMPDIR/printer_data/config"; }
    log_warn() { echo "WARN $*"; }
    export -f stop_service host_mod_destruct_blocked klipper_config_dir log_warn
    ASSUME_YES=true
    HELIX_INSTALL_DIRS=""
    HELIX_INIT_SCRIPTS=""
    INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR"
    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var/lib/helixscreen"
    export HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root/.helixscreen"
    install_sudo_rm_shim "$BATS_TEST_TMPDIR"
}

@test "clean install mode wipes user config but carries the disabled-services ledger, or says it could not" {
    stage_clean
    mkdir -p "$PD_HELIX"
    echo '{"theme":"dark"}' > "$PD_HELIX/settings.json"
    echo "$LEDGER" > "$PD_HELIX/.disabled_services"
    uninstall_qidi_3mf_thumbs() { echo ran >> "$BATS_TEST_TMPDIR/thumbs_removed"; }
    run clean_old_installation k1
    [ "$status" -eq 0 ]
    [ -s "$BATS_TEST_TMPDIR/thumbs_removed" ] || fail "3mf thumbnail units left behind"
    [ ! -f "$PD_HELIX/settings.json" ]
    grep -qF "$LEDGER" "$PD_HELIX/.disabled_services"

    # The aside step's mv failing: the wipe is not held hostage by the carry.
    echo '{"theme":"dark"}' > "$PD_HELIX/settings.json"
    mock_command_script "mv" "exit 1"
    run clean_old_installation k1
    [ "$status" -eq 0 ]
    contains "Could not set the disabled-services ledger aside" "$output"
    [ ! -f "$PD_HELIX/settings.json" ]
}

@test "clean install mode rescues a keep file a killed carry left stranded" {
    stage_clean
    echo "$LEDGER" > "$PD_CONFIG/.disabled_services.clean-keep"
    run clean_old_installation k1
    [ "$status" -eq 0 ]
    grep -qF "$LEDGER" "$PD_HELIX/.disabled_services"
    [ ! -e "$PD_CONFIG/.disabled_services.clean-keep" ]
}

setup_real_extract() {
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_RELEASE_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    # Interactive install, not a self-update: the standard swap path.
    _has_no_new_privs() { return 1; }
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    # common.sh carries the real kill_process_by_name (pidof); the sandbox
    # stub from setup() must win again after sourcing it.
    kill_process_by_name() { return 1; }
    export -f kill_process_by_name

    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    mkdir -p "$TMP_DIR"

    local staging="$BATS_TEST_TMPDIR/staging"
    mkdir -p "$staging/helixscreen/bin" "$staging/helixscreen/config" \
             "$staging/helixscreen/ui_xml" "$staging/helixscreen/assets"
    create_fake_elf "$staging/helixscreen/bin/helix-screen" "$2" "$3"
    chmod +x "$staging/helixscreen/bin/helix-screen"
    echo '{}' > "$staging/helixscreen/config/settings.json"
    tar -czf "$TMP_DIR/helixscreen.tar.gz" -C "$staging" helixscreen

    INSTALL_DIR="$1"
    export INSTALL_DIR
}

@test "extract_release restores config dotfiles across the fresh-install swap" {
    # pi builds are aarch64
    setup_real_extract "$BATS_TEST_TMPDIR/opt/helixscreen" 02 b7

    mkdir -p "$INSTALL_DIR/config"
    echo "sysv-chmod:/etc/init.d/S99start_app" > "$INSTALL_DIR/config/.disabled_services"
    echo keep > "$INSTALL_DIR/config/.user_state"
    echo stale > "$INSTALL_DIR/config/.helix-fresh-install"
    echo '{}' > "$INSTALL_DIR/config/settings.json"

    run extract_release "pi"
    [ "$status" -eq 0 ]
    # The swap path ran: the payload was moved aside.
    [ -d "${INSTALL_DIR}.old" ]

    grep -qF "sysv-chmod:/etc/init.d/S99start_app" "$INSTALL_DIR/config/.disabled_services"
    [ "$(cat "$INSTALL_DIR/config/.user_state")" = "keep" ]
    refute grep -q stale "$INSTALL_DIR/config/.helix-fresh-install"
}
