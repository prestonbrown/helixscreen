#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for the self-contained uninstall.sh
# Verifies the bundled script works correctly without lib/ dependencies

setup() {
    load helpers
    skip_line_tracking
    install_gnu_sed_shim

    # Source the bundled uninstall.sh (the case guard skips main)
    . "$UNINSTALL_BUNDLE"

    # Override globals for testing
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export HELIX_INSTALL_DIRS="$BATS_TEST_TMPDIR/opt/helixscreen"
    export HELIX_INIT_SCRIPTS=""
    export HELIX_PROCESSES=""
    export PREVIOUS_UIS=""
    export PREVIOUS_UI_SCRIPT=""
    export INIT_SYSTEM="sysv"
    export AD5M_FIRMWARE=""
    export SUDO=""

    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var/lib/helixscreen"
    export HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root/.helixscreen"
}

@test "main rejects unknown options" {
    # Override platform/permission functions to prevent actual detection
    detect_platform() { echo "unsupported"; }
    set_install_paths() { :; }
    check_permissions() { :; }
    detect_init_system() { INIT_SYSTEM="sysv"; }

    run main --bogus
    [ "$status" -eq 1 ]
}

@test "stop_helixscreen stops every init slot, past one that fails or is absent" {
    local log="$BATS_TEST_TMPDIR/stop.log"
    local ok="$BATS_TEST_TMPDIR/S80helixscreen" bad="$BATS_TEST_TMPDIR/S90helixscreen"
    printf '#!/bin/sh\necho stop >> "%s"\nexit 1\n' "$log" > "$bad"
    printf '#!/bin/sh\necho stop >> "%s"\n' "$log" > "$ok"
    chmod +x "$ok" "$bad"
    INIT_SCRIPT_DEST=""
    HELIX_INIT_SCRIPTS="$BATS_TEST_TMPDIR/nonexistent $bad $ok"
    HELIX_PROCESSES="fake_helix_process"
    mock_command_fail "killall"
    mock_command_fail "pidof"
    run stop_helixscreen
    [ "$status" -eq 0 ]
    [ "$(wc -l < "$log" | tr -d ' ')" -eq 2 ]
}

@test "remove_service removes every init script location, ignoring absent ones" {
    local s1="$BATS_TEST_TMPDIR/S80" s2="$BATS_TEST_TMPDIR/S90" s3="$BATS_TEST_TMPDIR/S99"
    touch "$s1" "$s2" "$s3"
    INIT_SCRIPT_DEST="$s1"
    HELIX_INIT_SCRIPTS="$s2 $BATS_TEST_TMPDIR/also_gone $s3"
    remove_service
    [ ! -f "$s1" ] && [ ! -f "$s2" ] && [ ! -f "$s3" ]
}

@test "remove_installation removes every listed root and the -repo clone, and nothing else" {
    local full="$BATS_TEST_TMPDIR/loc1" partial="$BATS_TEST_TMPDIR/loc2" empty="$BATS_TEST_TMPDIR/loc3"
    local other="$BATS_TEST_TMPDIR/other_software" d
    mkdir -p "$INSTALL_DIR/bin" "${INSTALL_DIR}-repo" "$full/bin" "$partial/config" "$empty" "$other"
    touch "$INSTALL_DIR/bin/helix-screen" "$full/bin/helix-screen" "$other/important_file"
    echo '{}' > "$partial/config/settings.json"
    HELIX_INSTALL_DIRS="$INSTALL_DIR $full $partial $empty"
    remove_installation
    for d in "$INSTALL_DIR" "${INSTALL_DIR}-repo" "$full" "$partial" "$empty"; do
        [ ! -e "$d" ] || { echo "row: $d: survived"; return 1; }
    done
    [ -f "$other/important_file" ]
    # Nothing installed is not an error.
    remove_installation
}

@test "reenable_disabled_services removes a sysv-created script" {
    mkdir -p "$INSTALL_DIR/config"
    local script="$BATS_TEST_TMPDIR/S99creality-backend" stops="$BATS_TEST_TMPDIR/stops.log"
    printf '#!/bin/sh\necho "stopped $0" >> "%s"\n' "$stops" > "$script"
    chmod +x "$script"

    echo "sysv-created:$script" > "$INSTALL_DIR/config/.disabled_services"

    reenable_disabled_services
    grep -qF "stopped $script" "$stops"
    [ ! -f "$script" ]
}

@test "remove_update_manager_section takes our section only, backing up the original" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    remove_update_manager_section

    MOONRAKER_CONF_PATHS="$conf"
    printf '[server]\nhost: 0.0.0.0\n\n# HelixScreen Update Manager\n# Added by HelixScreen installer - enables one-click updates\n[update_manager helixscreen]\ntype: zip\nrepo: prestonbrown/helixscreen\npath: /opt/helixscreen\nmanaged_services: helixscreen\n\n[update_manager mainsail]\ntype: web\n' > "$conf"
    remove_update_manager_section
    refute_grep 'update_manager helixscreen' "$conf"
    grep -q 'update_manager mainsail' "$conf"
    grep -q '\[server\]' "$conf"
    grep -q 'update_manager helixscreen' "${conf}.bak.helixscreen-uninstall"

    # A conf with no section of ours, or one cut off mid-line, is not an error.
    remove_update_manager_section
    grep -q '\[server\]' "$conf"
    printf "[update_manager helixscreen]\ntype: zip\nchannel:" > "$conf"
    remove_update_manager_section
    [ -f "$conf" ]
}

@test "remove_update_manager_section cleans a stanza moonraker.conf includes" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    local included="$BATS_TEST_TMPDIR/mainsail.conf"
    printf '[server]\nhost: 0.0.0.0\n\n[include mainsail.conf]\n' > "$conf"
    printf '[update_manager mainsail]\ntype: web\n\n[update_manager helixscreen]\ntype: web\npath: /opt/helixscreen\n' \
        > "$included"

    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="$conf"

    remove_update_manager_section

    refute grep -q 'update_manager helixscreen' "$included"
    grep -q 'update_manager mainsail' "$included"
    grep -q '^\[include mainsail.conf\]' "$conf"
}

setup_helix_print_symlink() {
    local root="$BATS_TEST_TMPDIR/moonraker"
    mkdir -p "$root/moonraker/components/update_manager"
    ln -sf "$INSTALL_DIR/moonraker-plugin/helix_print.py" \
           "$root/moonraker/components/helix_print.py"
    MOONRAKER_SRC_PATHS="$root"
    HELIX_PRINT_SYMLINK="$root/moonraker/components/helix_print.py"
}

# A Moonraker source tree with no plugin in it.
setup_bare_moonraker_src() {
    local root="$BATS_TEST_TMPDIR/moonraker"
    mkdir -p "$root/moonraker/components/update_manager"
    MOONRAKER_SRC_PATHS="$root"
}

# Sets HELIX_PRINT_CONF and the discovery overrides. Same subshell caveat.
create_helix_print_conf() {
    HELIX_PRINT_CONF="$BATS_TEST_TMPDIR/moonraker.conf"
    cat > "$HELIX_PRINT_CONF" << 'CONF'
[server]
host: 0.0.0.0

[helix_print]
enabled: True
temp_dir: .helix_temp

[update_manager mainsail]
type: web
CONF
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$HELIX_PRINT_CONF"
}

install_plugin_script_stub() {
    local exit_code="$1" symlink="$2" conf="$3"
    mkdir -p "$INSTALL_DIR/moonraker-plugin"
    cat > "$INSTALL_DIR/moonraker-plugin/install.sh" << EOF
#!/bin/sh
printf '%s\n' "\$@" > "$BATS_TEST_TMPDIR/plugin-stub.args"
rm -f "$symlink"
sed -i'.orig' '/^\[helix_print\]/,/^enabled/d' "$conf" && rm -f "$conf.orig"
exit $exit_code
EOF
    chmod +x "$INSTALL_DIR/moonraker-plugin/install.sh"
}

@test "remove_moonraker_plugin delegates to the bundled plugin installer" {
    local symlink conf
    setup_helix_print_symlink
    create_helix_print_conf
    symlink="$HELIX_PRINT_SYMLINK"
    conf="$HELIX_PRINT_CONF"
    install_plugin_script_stub 0 "$symlink" "$conf"

    remove_moonraker_plugin

    grep -q -- '--uninstall-auto' "$BATS_TEST_TMPDIR/plugin-stub.args"
    refute test -L "$symlink"
    refute_grep '^\[helix_print\]' "$conf"
    # The delegate did the work, so the inline pass had nothing to back up.
    refute test -e "${conf}.bak.helixscreen-uninstall"
    grep -q '\[server\]' "$conf"
    grep -q 'update_manager mainsail' "$conf"
}

@test "remove_moonraker_plugin is a no-op when the plugin was never installed" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    cat > "$conf" << 'CONF'
[server]
host: 0.0.0.0
CONF
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"
    setup_bare_moonraker_src
    install_plugin_script_stub 0 "/nonexistent" "$conf"

    run remove_moonraker_plugin
    [ "$status" -eq 0 ]

    # The plugin installer is never even invoked.
    refute test -e "$BATS_TEST_TMPDIR/plugin-stub.args"
    grep -q '\[server\]' "$conf"
}

@test "remove_moonraker_plugin removes link and section however the plugin installer ends" {
    local exit_code symlink conf
    for exit_code in 2 1 missing; do
        echo "row: $exit_code"
        rm -rf "$INSTALL_DIR/moonraker-plugin"
        setup_helix_print_symlink
        create_helix_print_conf
        symlink="$HELIX_PRINT_SYMLINK" conf="$HELIX_PRINT_CONF"
        rm -f "$conf".bak*
        case $exit_code in
            2) install_plugin_script_stub 2 "$symlink" "$conf" ;;
            1)  # Exits nonzero without removing anything.
                mkdir -p "$INSTALL_DIR/moonraker-plugin"
                printf '#!/bin/sh\nexit 1\n' > "$INSTALL_DIR/moonraker-plugin/install.sh"
                chmod +x "$INSTALL_DIR/moonraker-plugin/install.sh" ;;
        esac
        remove_moonraker_plugin 2>"$BATS_TEST_TMPDIR/plugin.log" || { echo "row: $exit_code: failed"; return 1; }
        [ ! -L "$symlink" ] || { echo "row: $exit_code: link left"; return 1; }
        refute_grep '^\[helix_print\]' "$conf"
        grep -q 'update_manager mainsail' "$conf" || { echo "row: $exit_code: lost a section"; return 1; }
        [ "$exit_code" != 2 ] || grep -q 'needs a look' "$BATS_TEST_TMPDIR/plugin.log"
        [ "$exit_code" != missing ] || [ -f "${conf}.bak.helixscreen-uninstall" ]
    done
}

@test "remove_moonraker_plugin finds the plugin in the nested Creality layout" {
    # /usr/data/moonraker/moonraker/moonraker/components - what a K1/K2 has.
    local root="$BATS_TEST_TMPDIR/usr-data-moonraker"
    mkdir -p "$root/moonraker/moonraker/components/update_manager"
    ln -sf "$INSTALL_DIR/moonraker-plugin/helix_print.py" \
           "$root/moonraker/moonraker/components/helix_print.py"
    MOONRAKER_SRC_PATHS="$root"
    create_helix_print_conf

    remove_moonraker_plugin 2>/dev/null

    refute test -L "$root/moonraker/moonraker/components/helix_print.py"
    refute_grep '^\[helix_print\]' "$HELIX_PRINT_CONF"
}

@test "remove_moonraker_plugin edits an included conf through its symlink, keeping link and mode" {
    local symlink conf inc real
    setup_helix_print_symlink
    symlink="$HELIX_PRINT_SYMLINK"
    conf="$BATS_TEST_TMPDIR/cfg/moonraker.conf"
    inc="$BATS_TEST_TMPDIR/cfg/conf.d/helix.conf"
    real="$BATS_TEST_TMPDIR/config-repo/helix.conf"
    mkdir -p "$(dirname "$inc")" "$(dirname "$real")"
    printf '[server]\nhost: 0.0.0.0\n\n[include conf.d/*.conf]\n' > "$conf"
    printf '[helix_print]\nenabled: True\n\n[octoprint_compat]\n' > "$real"
    chmod 0640 "$real"
    ln -s "$real" "$inc"
    cp "$conf" "$BATS_TEST_TMPDIR/conf.before"
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"
    remove_moonraker_plugin 2>/dev/null
    refute test -L "$symlink"
    [ -L "$inc" ] || fail "the include's symlink was replaced by a regular file"
    refute_grep '^\[helix_print\]' "$real"
    grep -q '^\[octoprint_compat\]' "$real" || fail "the include's other sections were lost"
    [ "$(stat -c %a "$real")" = 640 ] || fail "mode $(stat -c %a "$real")"
    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$conf" || fail "moonraker.conf itself was edited"
}

@test "remove_moonraker_plugin follows an absolute include as a chrooted Moonraker reads it" {
    local chroot="$BATS_TEST_TMPDIR/data/.mod/.forge-x"
    local proc="$BATS_TEST_TMPDIR/proc"
    local conf="$chroot/root/printer_data/config/moonraker.conf"
    local inc="$chroot/root/printer_data/config/helix.conf"
    mkdir -p "$(dirname "$conf")" "$proc/1925"
    printf '%s\0' /root/moonraker-env/bin/python3 /root/moonraker/moonraker/moonraker.py \
        > "$proc/1925/cmdline"
    ln -s "$chroot" "$proc/1925/root"
    printf '[server]\nhost: 0.0.0.0\n\n[include /root/printer_data/config/helix.conf]\n' > "$conf"
    printf '[helix_print]\nenabled: True\n\n[octoprint_compat]\n' > "$inc"
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"

    HELIX_PROC_ROOT="$proc" remove_moonraker_plugin 2>/dev/null

    refute_grep '^\[helix_print\]' "$inc"
    grep -q '^\[octoprint_compat\]' "$inc" || fail "the include's other sections were lost"
}

@test "remove_moonraker_plugin removes a git-clone updater entry, with or without the plugin section" {
    local name extra conf="$BATS_TEST_TMPDIR/cfg/moonraker.conf"
    local entry='\n[update_manager helix_print]\ntype: git_repo\npath: ~/helix_print\nmanaged_services: moonraker\n'
    mkdir -p "$(dirname "$conf")"
    setup_helix_print_symlink
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"
    for name in section bare; do
        echo "row: $name"
        extra=""
        [ "$name" = bare ] || extra='\n#~# --- HelixPrint Plugin ---\n[helix_print]\n# enabled: True\n'
        printf '[server]\nhost: 0.0.0.0\n' > "$conf"
        cp "$conf" "$BATS_TEST_TMPDIR/conf.before"
        printf "$extra$entry" >> "$conf"
        remove_moonraker_plugin 2>/dev/null
        refute_grep 'helix_print' "$conf"
        [ "$(grep . "$conf")" = "$(grep . "$BATS_TEST_TMPDIR/conf.before")" ] ||
            { echo "row: $name: $(cat "$conf")"; return 1; }
    done
}

@test "restore_stock_firmware_ui puts the stock AD5M screen back in auto_run.sh" {
    local auto_run="$BATS_TEST_TMPDIR/auto_run.sh" shipped="$BATS_TEST_TMPDIR/restore.sh"
    echo "# Disabled by HelixScreen: /opt/PROGRAM/ffstartup-arm" > "$auto_run"
    declare -f restore_stock_firmware_ui | sed "s|/opt/auto_run.sh|$auto_run|g" > "$shipped"
    . "$shipped"
    restore_stock_firmware_ui
    grep -qx "/opt/PROGRAM/ffstartup-arm" "$auto_run"
}

@test "the uninstaller names every install root, init slot and cache, and kills the watchdog first" {
    local p
    for p in helixscreen_active S80helixscreen S90helixscreen S99helixscreen \
        /root/printer_software/helixscreen /opt/helixscreen /usr/data/helixscreen \
        /data/helixscreen/cache /usr/data/helixscreen/cache /var/tmp/helix_; do
        grep -qF "$p" "$UNINSTALL_BUNDLE" || { echo "row: $p: not in the uninstaller"; return 1; }
    done
    grep "HELIX_PROCESSES=" "$UNINSTALL_BUNDLE" | grep -q "helix-watchdog.*helix-screen"
}

@test "clean_helix_state_dirs removes all four state directories" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/lava"
    local d dirs="$KLIPPER_HOME/.helixscreen $BATS_TEST_TMPDIR/opt/.helixscreen $HELIX_STATE_VAR_LIB $HELIX_STATE_ROOT_HOME"
    for d in $dirs; do
        mkdir -p "$d"
        touch "$d/settings.json.backup"
    done
    run clean_helix_state_dirs
    [ "$status" -eq 0 ]
    for d in $dirs; do
        [ ! -e "$d" ] || { echo "row: $d: survived"; return 1; }
    done
}

@test "install dirs for run: a home install root holding our binary joins the sweep" {
    local home_root="$BATS_TEST_TMPDIR/home/pi/helixscreen"
    mkdir -p "$home_root/bin"
    : > "$home_root/bin/helix-screen"
    chmod +x "$home_root/bin/helix-screen"
    INSTALL_DIR="$home_root/"

    run helix_install_dirs_for_run
    [ "$status" -eq 0 ]
    [ "$output" = "$HELIX_INSTALL_DIRS $home_root" ]
}

@test "install dirs for run: a root that is not provably our install stays off the sweep" {
    local t="$BATS_TEST_TMPDIR" name dir real out real_home="$HOME"
    while IFS='|' read -r name dir real; do
        HOME="$real_home" HOST_MOD_ROOT="" INSTALL_DIR="$t/$dir"
        mkdir -p "$t/${real:-$dir}/bin" "$(dirname "$t/$dir")"
        : > "$t/${real:-$dir}/bin/helix-screen"
        chmod +x "$t/${real:-$dir}/bin/helix-screen"
        case $name in
            "no binary") rm "$t/$dir/bin/helix-screen" ;;
            "mod host root") HOST_MOD_ROOT="$t/opt/config/mod" ;;
            "symlink elsewhere") ln -s "$t/$real" "$t/$dir" ;;
            "is HOME") HOME="$t/$dir" ;;
        esac
        out=$(helix_install_dirs_for_run)
        [ "$out" = "$HELIX_INSTALL_DIRS" ] || { echo "row: $name: $out"; return 1; }
    done <<'ROWS'
no binary|r1/home/pi/helixscreen|
not named like ours|r2/home/pi/printer_data|
already listed|opt/helixscreen|
mod host root|opt/config/mod/.shell/helixscreen|
backup directory|r3/home/pi/helixscreen-backup|
symlink elsewhere|r4/home/pi/helixscreen|r4/elsewhere/helixscreen
is HOME|r5/home/helixscreen|
ROWS
}

@test "undo_seeded_settings removes the marker, names the printer and leaves settings.json byte-identical" {
    SEED_STATE_FILE="$INSTALL_DIR/config/.seeded_settings"
    SETTINGS_FILE="$INSTALL_DIR/config/settings.json"
    mkdir -p "$INSTALL_DIR/config"
    echo "settings:sovol_sv06_ace" > "$SEED_STATE_FILE"
    echo '{"input":{"calibration":{"valid":true,"a":1.66}}}' > "$SETTINGS_FILE"
    cp "$SETTINGS_FILE" "$BATS_TEST_TMPDIR/settings.before"
    log_info() { echo "$*"; }
    run undo_seeded_settings
    [ "$status" -eq 0 ]
    contains "sovol_sv06_ace" "$output"
    [ ! -f "$SEED_STATE_FILE" ]
    cmp "$BATS_TEST_TMPDIR/settings.before" "$SETTINGS_FILE"
    # No marker is not an error.
    run undo_seeded_settings
    [ "$status" -eq 0 ]
}
