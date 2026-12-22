#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for the self-contained uninstall.sh
# Verifies the bundled script works correctly without lib/ dependencies

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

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

    # Redirect clean_helix_state_dirs' hardcoded sweep paths so tests don't
    # touch the dev box's real /var/lib/helixscreen or /root/.helixscreen
    # (which may contain root-owned content the test user can't remove).
    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var/lib/helixscreen"
    export HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root/.helixscreen"
}

# Self-contained verification

# Argument parsing

@test "main --help exits 0" {
    run main --help
    [ "$status" -eq 0 ]
    echo "$output" | grep -q "HelixScreen Uninstaller"
}

@test "main --help shows --force option" {
    run main --help
    echo "$output" | grep -q "\-\-force"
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

# stop_helixscreen

@test "stop_helixscreen tries all init script locations" {
    local log="$BATS_TEST_TMPDIR/stop.log"

    # Create fake init scripts
    local script1="$BATS_TEST_TMPDIR/S80helixscreen"
    local script2="$BATS_TEST_TMPDIR/S90helixscreen"
    printf '#!/bin/sh\necho "stop $0" >> "%s"\n' "$log" > "$script1"
    printf '#!/bin/sh\necho "stop $0" >> "%s"\n' "$log" > "$script2"
    chmod +x "$script1" "$script2"

    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST=""
    HELIX_INIT_SCRIPTS="$script1 $script2"
    HELIX_PROCESSES=""

    stop_helixscreen
    [ -f "$log" ]
    [ "$(wc -l < "$log" | tr -d ' ')" -eq 2 ]
}

# remove_service

@test "remove_service removes sysv init scripts" {
    local script="$BATS_TEST_TMPDIR/S90helixscreen"
    touch "$script"

    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST="$script"
    HELIX_INIT_SCRIPTS=""

    remove_service
    [ ! -f "$script" ]
}

@test "remove_service removes all known init script locations" {
    local s1="$BATS_TEST_TMPDIR/S80"
    local s2="$BATS_TEST_TMPDIR/S90"
    touch "$s1" "$s2"

    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST=""
    HELIX_INIT_SCRIPTS="$s1 $s2"

    remove_service
    [ ! -f "$s1" ]
    [ ! -f "$s2" ]
}

# remove_installation

@test "remove_installation removes install directory" {
    mkdir -p "$INSTALL_DIR/bin"
    touch "$INSTALL_DIR/bin/helix-screen"

    remove_installation
    [ ! -d "$INSTALL_DIR" ]
}

@test "remove_installation removes updater repo clone" {
    mkdir -p "$INSTALL_DIR"
    mkdir -p "${INSTALL_DIR}-repo"

    remove_installation
    [ ! -d "${INSTALL_DIR}-repo" ]
}

@test "remove_installation cleans cache directories" {
    local cache="$BATS_TEST_TMPDIR/helix_thumbs"
    mkdir -p "$cache"
    mkdir -p "$INSTALL_DIR"

    # Override HELIX_INSTALL_DIRS to only check our test dir
    HELIX_INSTALL_DIRS="$INSTALL_DIR"

    # Can't test system cache dirs, but verify no crash
    run remove_installation
    [ "$status" -eq 0 ]
}

@test "remove_installation warns when no installation found" {
    INSTALL_DIR="$BATS_TEST_TMPDIR/nonexistent"
    HELIX_INSTALL_DIRS="$BATS_TEST_TMPDIR/also_nonexistent"

    run remove_installation
    [ "$status" -eq 0 ]
}

@test "remove_installation checks all HELIX_INSTALL_DIRS" {
    local dir1="$BATS_TEST_TMPDIR/dir1"
    local dir2="$BATS_TEST_TMPDIR/dir2"
    mkdir -p "$dir1" "$dir2"

    INSTALL_DIR="$BATS_TEST_TMPDIR/primary"  # doesn't exist
    HELIX_INSTALL_DIRS="$dir1 $dir2"

    remove_installation
    [ ! -d "$dir1" ]
    [ ! -d "$dir2" ]
}

@test "remove_installation calls reenable_disabled_services before removing" {
    mkdir -p "$INSTALL_DIR/config"

    # Create a state file with a test entry
    local test_script="$BATS_TEST_TMPDIR/S99test"
    touch "$test_script"
    chmod -x "$test_script"
    echo "sysv-chmod:$test_script" > "$INSTALL_DIR/config/.disabled_services"

    remove_installation

    # The script should have been re-enabled before the dir was removed
    [ -x "$test_script" ]
    [ ! -d "$INSTALL_DIR" ]
}

# reenable_disabled_services (in the bundled context)

@test "reenable_disabled_services removes a sysv-created script" {
    # sysv-created entries are init scripts HelixScreen itself wrote (the K1
    # Creality backend, prestonbrown/helixscreen#1468); the reversal is
    # stop-and-remove, so the restored stock script has no twin competing
    # with it at the same boot slot.
    mkdir -p "$INSTALL_DIR/config"
    local script="$BATS_TEST_TMPDIR/S99creality-backend" stops="$BATS_TEST_TMPDIR/stops.log"
    printf '#!/bin/sh\necho "stopped $0" >> "%s"\n' "$stops" > "$script"
    chmod +x "$script"

    echo "sysv-created:$script" > "$INSTALL_DIR/config/.disabled_services"

    reenable_disabled_services
    grep -qF "stopped $script" "$stops"
    [ ! -f "$script" ]
}

# Moonraker (remove_update_manager_section)

@test "remove_update_manager_section cleans moonraker.conf" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    cat > "$conf" << 'CONF'
[server]
host: 0.0.0.0

# HelixScreen Update Manager
# Added by HelixScreen installer - enables one-click updates
[update_manager helixscreen]
type: zip
channel: stable
repo: prestonbrown/helixscreen
path: /opt/helixscreen
managed_services: helixscreen

[update_manager mainsail]
type: web
CONF

    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="$conf"

    remove_update_manager_section

    # helixscreen section should be gone
    refute grep -q 'update_manager helixscreen' "$conf"
    # mainsail section should remain
    grep -q 'update_manager mainsail' "$conf"
    # server section should remain
    grep -q '\[server\]' "$conf"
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

@test "remove_update_manager_section handles no moonraker.conf" {
    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"

    run remove_update_manager_section
    [ "$status" -eq 0 ]
}

@test "remove_update_manager_section handles no helixscreen section" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    cat > "$conf" << 'CONF'
[server]
host: 0.0.0.0
CONF

    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="$conf"

    run remove_update_manager_section
    [ "$status" -eq 0 ]
    grep -q '\[server\]' "$conf"
}

# Moonraker (remove_moonraker_plugin)

# A Moonraker source tree in the plain-checkout layout, with the plugin
# symlinked into its components dir the way the plugin install leaves it. The
# link points into the install tree, so it dangles once the install dir is
# gone - which is exactly the state an uninstall has to recognise.
# Sets HELIX_PRINT_SYMLINK and MOONRAKER_SRC_PATHS. Called directly, never
# through $(...): a subshell would swallow both assignments.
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

# Stand-in for the install tree's moonraker-plugin/install.sh: records the
# arguments it was called with, performs the removals a real --uninstall-auto
# would, and exits with the status the test asks for.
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

@test "remove_moonraker_plugin warns but succeeds when the plugin installer exits 2" {
    local symlink conf rc=0
    setup_helix_print_symlink
    create_helix_print_conf
    symlink="$HELIX_PRINT_SYMLINK"
    conf="$HELIX_PRINT_CONF"
    install_plugin_script_stub 2 "$symlink" "$conf"

    remove_moonraker_plugin 2>"$BATS_TEST_TMPDIR/plugin.log" || rc=$?

    [ "$rc" -eq 0 ]
    grep -q 'needs a look' "$BATS_TEST_TMPDIR/plugin.log"
    refute test -L "$symlink"
}

@test "remove_moonraker_plugin finishes the job when the plugin installer fails" {
    local symlink conf rc=0
    setup_helix_print_symlink
    create_helix_print_conf
    symlink="$HELIX_PRINT_SYMLINK"
    conf="$HELIX_PRINT_CONF"
    # Exits nonzero without removing anything.
    mkdir -p "$INSTALL_DIR/moonraker-plugin"
    printf '#!/bin/sh\nexit 1\n' > "$INSTALL_DIR/moonraker-plugin/install.sh"
    chmod +x "$INSTALL_DIR/moonraker-plugin/install.sh"

    remove_moonraker_plugin 2>"$BATS_TEST_TMPDIR/plugin.log" || rc=$?

    [ "$rc" -eq 0 ]
    refute test -L "$symlink"
    refute_grep '^\[helix_print\]' "$conf"
}

@test "remove_moonraker_plugin removes the plugin inline when the installer script is gone" {
    local symlink conf
    setup_helix_print_symlink
    create_helix_print_conf
    symlink="$HELIX_PRINT_SYMLINK"
    conf="$HELIX_PRINT_CONF"
    refute test -e "$INSTALL_DIR/moonraker-plugin/install.sh"

    remove_moonraker_plugin 2>/dev/null

    refute test -L "$symlink"
    refute_grep '^\[helix_print\]' "$conf"
    [ -f "${conf}.bak.helixscreen-uninstall" ]
    grep -q '\[server\]' "$conf"
    grep -q 'update_manager mainsail' "$conf"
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

@test "remove_moonraker_plugin removes a [helix_print] that moonraker.conf includes" {
    # Only the inline pass runs here (no install tree), so this is the main
    # installer's own detection: it must follow [include] the way the plugin's
    # install.sh does.
    local symlink conf inc
    setup_helix_print_symlink
    symlink="$HELIX_PRINT_SYMLINK"
    conf="$BATS_TEST_TMPDIR/cfg/moonraker.conf"
    inc="$BATS_TEST_TMPDIR/cfg/conf.d/helix.conf"
    mkdir -p "$(dirname "$inc")"
    printf '[server]\nhost: 0.0.0.0\n\n[include conf.d/*.conf]\n' > "$conf"
    printf '[helix_print]\nenabled: True\n\n[octoprint_compat]\n' > "$inc"
    cp "$conf" "$BATS_TEST_TMPDIR/conf.before"
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"

    remove_moonraker_plugin 2>/dev/null

    refute test -L "$symlink"
    refute_grep '^\[helix_print\]' "$inc"
    grep -q '^\[octoprint_compat\]' "$inc" || fail "the include's other sections were lost"
    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$conf" || fail "moonraker.conf itself was edited"
}

@test "remove_moonraker_plugin edits an included conf through its symlink, keeping link and mode" {
    local symlink conf inc real
    setup_helix_print_symlink
    conf="$BATS_TEST_TMPDIR/cfg/moonraker.conf"
    inc="$BATS_TEST_TMPDIR/cfg/helix.conf"
    real="$BATS_TEST_TMPDIR/config-repo/helix.conf"
    mkdir -p "$(dirname "$conf")" "$(dirname "$real")"
    printf '[server]\nhost: 0.0.0.0\n\n[include helix.conf]\n' > "$conf"
    printf '[helix_print]\nenabled: True\n\n[octoprint_compat]\n' > "$real"
    chmod 0640 "$real"
    ln -s "$real" "$inc"
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"

    remove_moonraker_plugin 2>/dev/null

    [ -L "$inc" ] || fail "the include's symlink was replaced by a regular file"
    refute_grep '^\[helix_print\]' "$real"
    grep -q '^\[octoprint_compat\]' "$real" || fail "the include's other sections were lost"
    [ "$(stat -c %a "$real")" = 640 ] || fail "mode $(stat -c %a "$real")"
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

@test "remove_moonraker_plugin removes the updater entry a git-clone plugin install wrote" {
    local symlink conf
    setup_helix_print_symlink
    symlink="$HELIX_PRINT_SYMLINK"
    conf="$BATS_TEST_TMPDIR/cfg/moonraker.conf"
    mkdir -p "$(dirname "$conf")"
    printf '[server]\nhost: 0.0.0.0\n' > "$conf"
    cp "$conf" "$BATS_TEST_TMPDIR/conf.before"
    printf '\n#~# --- HelixPrint Plugin ---\n[helix_print]\n# enabled: True\n\n[update_manager helix_print]\ntype: git_repo\npath: ~/helix_print\nmanaged_services: moonraker\n' >> "$conf"
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"

    remove_moonraker_plugin 2>/dev/null

    refute test -L "$symlink"
    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$conf" ||
        fail "moonraker.conf differs: $(diff "$BATS_TEST_TMPDIR/conf.before" "$conf")"
}

@test "remove_moonraker_plugin cleans an updater entry left with no [helix_print] beside it" {
    local conf
    conf="$BATS_TEST_TMPDIR/cfg/moonraker.conf"
    mkdir -p "$(dirname "$conf")"
    printf '[server]\nhost: 0.0.0.0\n\n[update_manager helix_print]\ntype: git_repo\npath: ~/helix_print\n' > "$conf"
    KLIPPER_HOME=""
    KLIPPER_CONFIG_DIR=""
    MOONRAKER_CONF_PATHS="$conf"

    remove_moonraker_plugin 2>/dev/null

    refute_grep '^\[update_manager helix_print\]' "$conf"
    grep -qx 'host: 0.0.0.0' "$conf" || fail "the rest of the file was lost: $(cat "$conf")"
}

@test "uninstall removes the plugin before the install tree goes away" {
    # Two uninstall paths reach this: uninstall(), which install.sh --uninstall
    # calls, and the standalone uninstaller's own main(), which does not go
    # through uninstall() at all.
    local calls plugin_line removal_line
    calls=$(grep -c 'remove_moonraker_plugin || true' "$UNINSTALL_BUNDLE")
    [ "$calls" -eq 2 ] || fail "want 2 remove_moonraker_plugin call sites, found $calls"

    # main()'s call sits above its file removal, so the delegated
    # moonraker-plugin/install.sh is still on disk when it runs.
    plugin_line=$(grep -n 'remove_moonraker_plugin || true' "$UNINSTALL_BUNDLE" | tail -1 | cut -d: -f1)
    removal_line=$(grep -n '^    remove_installation$' "$UNINSTALL_BUNDLE" | tail -1 | cut -d: -f1)
    [ -n "$removal_line" ]
    [ "$plugin_line" -lt "$removal_line" ]
}

# ForgeX helpers

@test "restore_stock_firmware_ui restores commented line" {
    local auto_run="$BATS_TEST_TMPDIR/auto_run.sh"
    echo "# Disabled by HelixScreen: /opt/PROGRAM/ffstartup-arm" > "$auto_run"

    # Override only to retarget the path (the original hardcodes /opt/auto_run.sh).
    # The sed line mirrors forgex.sh exactly; install_gnu_sed_shim makes its GNU
    # -i form work on a BSD host.
    restore_stock_firmware_ui() {
        local auto_run="$BATS_TEST_TMPDIR/auto_run.sh"
        if [ -f "$auto_run" ] && \
           grep -q "^# Disabled by HelixScreen: /opt/PROGRAM/ffstartup-arm" "$auto_run"; then
            sed -i 's|^# Disabled by HelixScreen: /opt/PROGRAM/ffstartup-arm|/opt/PROGRAM/ffstartup-arm|' "$auto_run"
            return 0
        fi
        return 1
    }

    restore_stock_firmware_ui
    grep -q "^/opt/PROGRAM/ffstartup-arm" "$auto_run"
}

# kill_process_by_name

# Bundle regeneration

# Robustness: partial/corrupt state, missing dependencies, permission issues

@test "remove_installation handles partially removed install (bin gone, config remains)" {
    mkdir -p "$INSTALL_DIR/config"
    echo '{}' > "$INSTALL_DIR/config/settings.json"
    # bin/ directory is missing (partially removed)

    run remove_installation
    [ "$status" -eq 0 ]
    [ ! -d "$INSTALL_DIR" ]
}

@test "remove_installation handles empty install directory" {
    mkdir -p "$INSTALL_DIR"
    # Directory exists but is empty

    run remove_installation
    [ "$status" -eq 0 ]
    [ ! -d "$INSTALL_DIR" ]
}

@test "remove_installation handles multiple install locations simultaneously" {
    # Simulate a messy state: helix installed in two places
    local dir1="$BATS_TEST_TMPDIR/location1"
    local dir2="$BATS_TEST_TMPDIR/location2"
    mkdir -p "$dir1/bin" "$dir2/bin"
    touch "$dir1/bin/helix-screen" "$dir2/bin/helix-screen"

    INSTALL_DIR="$dir1"
    HELIX_INSTALL_DIRS="$dir1 $dir2"

    remove_installation
    [ ! -d "$dir1" ]
    [ ! -d "$dir2" ]
}

@test "stop_helixscreen handles init scripts that fail to stop" {
    local script="$BATS_TEST_TMPDIR/S90helixscreen"
    printf '#!/bin/sh\nexit 1\n' > "$script"
    chmod +x "$script"

    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST="$script"
    HELIX_INIT_SCRIPTS=""
    HELIX_PROCESSES=""

    # Should not fail even if stop returns error
    run stop_helixscreen
    [ "$status" -eq 0 ]
}

@test "remove_service handles already-removed init scripts" {
    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/nonexistent_script"
    HELIX_INIT_SCRIPTS="$BATS_TEST_TMPDIR/also_gone"

    run remove_service
    [ "$status" -eq 0 ]
}

@test "remove_update_manager_section handles malformed moonraker.conf" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    # Partial/truncated file
    printf "[update_manager helixscreen]\ntype: zip\nchannel:" > "$conf"

    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="$conf"

    run remove_update_manager_section
    [ "$status" -eq 0 ]
    # File should still exist
    [ -f "$conf" ]
}

@test "remove_update_manager_section creates backup before modifying" {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    cat > "$conf" << 'CONF'
[server]
host: 0.0.0.0

[update_manager helixscreen]
type: zip
CONF

    KLIPPER_HOME=""
    MOONRAKER_CONF_PATHS="$conf"

    remove_update_manager_section

    # Backup should exist
    [ -f "${conf}.bak.helixscreen-uninstall" ]
    # Backup should contain the original content
    grep -q 'update_manager helixscreen' "${conf}.bak.helixscreen-uninstall"
}

@test "remove_installation preserves non-helixscreen directories" {
    local other_dir="$BATS_TEST_TMPDIR/other_software"
    mkdir -p "$other_dir"
    touch "$other_dir/important_file"

    mkdir -p "$INSTALL_DIR"
    HELIX_INSTALL_DIRS="$INSTALL_DIR"

    remove_installation

    # Other directory should be untouched
    [ -d "$other_dir" ]
    [ -f "$other_dir/important_file" ]
}

@test "stop_helixscreen handles mixed init systems gracefully" {
    # Neither systemd nor init scripts exist
    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/nonexistent"
    HELIX_INIT_SCRIPTS="$BATS_TEST_TMPDIR/also_nonexistent"
    HELIX_PROCESSES="fake_helix_process"
    mock_command_fail "killall"
    mock_command_fail "pidof"

    run stop_helixscreen
    [ "$status" -eq 0 ]
}

# Regression: key patterns must exist in generated output

@test "regression: uninstall.sh kills watchdog before screen" {
    # Watchdog must be killed BEFORE helix-screen to prevent crash dialog
    local watchdog_line
    local screen_line
    watchdog_line=$(grep -n "helix-watchdog" "$UNINSTALL_BUNDLE" | grep "HELIX_PROCESSES" | head -1 | cut -d: -f1)
    [ -n "$watchdog_line" ]

    # In HELIX_PROCESSES, watchdog should come before screen
    grep "HELIX_PROCESSES=" "$UNINSTALL_BUNDLE" | grep -q "helix-watchdog.*helix-screen"
}

@test "regression: uninstall.sh removes helixscreen_active flag" {
    grep -q "helixscreen_active" "$UNINSTALL_BUNDLE"
}

@test "regression: uninstall.sh handles all three init script locations" {
    grep -q "S80helixscreen" "$UNINSTALL_BUNDLE"
    grep -q "S90helixscreen" "$UNINSTALL_BUNDLE"
    grep -q "S99helixscreen" "$UNINSTALL_BUNDLE"
}

@test "regression: uninstall.sh checks all install dir locations" {
    grep -q "/root/printer_software/helixscreen" "$UNINSTALL_BUNDLE"
    grep -q "/opt/helixscreen" "$UNINSTALL_BUNDLE"
    grep -q "/usr/data/helixscreen" "$UNINSTALL_BUNDLE"
}

@test "regression: uninstall.sh cleans platform cache directories" {
    grep -q "/data/helixscreen/cache" "$UNINSTALL_BUNDLE"
    grep -q "/usr/data/helixscreen/cache" "$UNINSTALL_BUNDLE"
}

@test "regression: uninstall.sh cleans /var/tmp helix directories" {
    grep -q "/var/tmp/helix_" "$UNINSTALL_BUNDLE"
}

# clean_helix_state_dirs — rolling config backup sweep on uninstall/clean
#
# These tests cover the configurable paths (INSTALL_PARENT/.helixscreen and
# KLIPPER_HOME/.helixscreen). The hardcoded /var/lib/helixscreen and
# /root/.helixscreen branches are exercised by the function but not asserted
# here — the test harness can't safely create or assert on real system paths.

@test "clean_helix_state_dirs removes \$KLIPPER_HOME/.helixscreen when present" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/lava"
    mkdir -p "$KLIPPER_HOME/.helixscreen"
    touch "$KLIPPER_HOME/.helixscreen/settings.json.backup"

    INSTALL_DIR=""  # skip the install-parent branch

    run clean_helix_state_dirs
    [ "$status" -eq 0 ]
    [ ! -d "$KLIPPER_HOME/.helixscreen" ]
}

@test "clean_helix_state_dirs removes \$INSTALL_PARENT/.helixscreen when present" {
    local parent="$BATS_TEST_TMPDIR/opt"
    INSTALL_DIR="$parent/helixscreen"
    mkdir -p "$parent/.helixscreen"
    touch "$parent/.helixscreen/self_restart_sentinel"

    KLIPPER_HOME=""  # skip the home branch

    run clean_helix_state_dirs
    [ "$status" -eq 0 ]
    [ ! -d "$parent/.helixscreen" ]
}

@test "uninstall.sh wires clean_helix_state_dirs into uninstall, clean, and bundle-uninstaller paths" {
    # Three call sites: uninstall() in lib/installer/uninstall.sh,
    # clean_old_installation() in same, and remove_installation() from
    # bundle-uninstaller.sh's MAIN block.
    [ "$(grep -c '^    clean_helix_state_dirs$' "$UNINSTALL_BUNDLE")" -eq 3 ]
}

@test "clean_helix_state_dirs honors HELIX_STATE_VAR_LIB override" {
    mkdir -p "$HELIX_STATE_VAR_LIB"
    touch "$HELIX_STATE_VAR_LIB/helixscreen.env.backup"
    INSTALL_DIR=""
    KLIPPER_HOME=""

    run clean_helix_state_dirs
    [ "$status" -eq 0 ]
    [ ! -d "$HELIX_STATE_VAR_LIB" ]
}

@test "clean_helix_state_dirs honors HELIX_STATE_ROOT_HOME override" {
    mkdir -p "$HELIX_STATE_ROOT_HOME"
    touch "$HELIX_STATE_ROOT_HOME/settings.json.backup"
    INSTALL_DIR=""
    KLIPPER_HOME=""

    run clean_helix_state_dirs
    [ "$status" -eq 0 ]
    [ ! -d "$HELIX_STATE_ROOT_HOME" ]
}

# helix_install_dirs_for_run: the run's own install root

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

@test "install dirs for run: a root without our binary stays off the sweep" {
    INSTALL_DIR="$BATS_TEST_TMPDIR/home/pi/helixscreen"
    mkdir -p "$INSTALL_DIR/bin"

    run helix_install_dirs_for_run
    [ "$output" = "$HELIX_INSTALL_DIRS" ]
}

@test "install dirs for run: a root not named like ours stays off the sweep" {
    INSTALL_DIR="$BATS_TEST_TMPDIR/home/pi/printer_data"
    mkdir -p "$INSTALL_DIR/bin"
    : > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"

    run helix_install_dirs_for_run
    [ "$output" = "$HELIX_INSTALL_DIRS" ]
}

@test "install dirs for run: a root already in the list is not repeated" {
    mkdir -p "$INSTALL_DIR/bin"
    : > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"

    run helix_install_dirs_for_run
    [ "$output" = "$HELIX_INSTALL_DIRS" ]
}

@test "install dirs for run: a firmware-mod host's install root stays off the sweep" {
    INSTALL_DIR="$BATS_TEST_TMPDIR/opt/config/mod/.shell/helixscreen"
    mkdir -p "$INSTALL_DIR/bin"
    : > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    HOST_MOD_ROOT="$BATS_TEST_TMPDIR/opt/config/mod"

    run helix_install_dirs_for_run
    [ "$output" = "$HELIX_INSTALL_DIRS" ]
}

@test "install dirs for run: a helixscreen-backup directory stays off the sweep" {
    INSTALL_DIR="$BATS_TEST_TMPDIR/home/pi/helixscreen-backup"
    mkdir -p "$INSTALL_DIR/bin"
    : > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"

    run helix_install_dirs_for_run
    [ "$output" = "$HELIX_INSTALL_DIRS" ]
}

@test "install dirs for run: a helixscreen symlink pointing elsewhere stays off the sweep" {
    local target="$BATS_TEST_TMPDIR/elsewhere/helixscreen"
    mkdir -p "$target/bin" "$BATS_TEST_TMPDIR/home/pi"
    : > "$target/bin/helix-screen"
    chmod +x "$target/bin/helix-screen"
    ln -s "$target" "$BATS_TEST_TMPDIR/home/pi/helixscreen"
    INSTALL_DIR="$BATS_TEST_TMPDIR/home/pi/helixscreen"

    run helix_install_dirs_for_run
    [ "$output" = "$HELIX_INSTALL_DIRS" ]
}

@test "install dirs for run: INSTALL_DIR=\$HOME holding our binary stays off the sweep" {
    local home="$BATS_TEST_TMPDIR/home/helixscreen"
    mkdir -p "$home/bin"
    : > "$home/bin/helix-screen"
    chmod +x "$home/bin/helix-screen"
    HOME="$home"
    INSTALL_DIR="$home"

    run helix_install_dirs_for_run
    [ "$output" = "$HELIX_INSTALL_DIRS" ]
}
