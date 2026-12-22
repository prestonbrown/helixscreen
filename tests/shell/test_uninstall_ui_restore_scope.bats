#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# WHICH screen UI the standalone uninstaller puts back.
#
# The uninstaller restores the UI HelixScreen displaced. What it must not do is
# hand the host back a UI the user had already switched off before installing:
# on a Pi that is a KlipperScreen the owner deliberately disabled, switched on
# again by an uninstall that only ever scanned the host for UI-shaped names.
#
# ${INSTALL_DIR}/config/.disabled_services is the only thing that tells the two
# cases apart, and it is gone by the time reenable_previous_ui() runs - the
# install directory is removed first - so reenable_disabled_services() publishes
# what it read. These drive the GENERATED uninstall.sh through both
# functions in the order main() calls them, so the handoff is under test too.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    install_gnu_sed_shim

    export MOCK_ROOT="$BATS_TEST_TMPDIR/host"
    mkdir -p "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/home/sovol/printer_data/build"

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export STATE_FILE="$INSTALL_DIR/config/.disabled_services"
    export SYSTEMCTL_LOG="$BATS_TEST_TMPDIR/systemctl.log"
    export START_LOG="$BATS_TEST_TMPDIR/started.log"
    : > "$SYSTEMCTL_LOG"

    # Redirect the bundle's absolute host paths into MOCK_ROOT, and drop the
    # trailing dispatch so sourcing only defines functions.
    BUNDLE="$BATS_TEST_TMPDIR/bundle_under_test.sh"
    sed -e "s|/etc/init\.d|$MOCK_ROOT/etc/init.d|g" \
        -e "s|/usr/bin/update-cosmos|$MOCK_ROOT/usr/bin/update-cosmos|g" \
        -e "s|/mnt/UDISK|$MOCK_ROOT/mnt/UDISK|g" \
        "$UNINSTALL_BUNDLE" \
        | sed '/^case "\${0##\*\/}" in$/,+2d' > "$BUNDLE"
    export BUNDLE
}

# Mock systemctl. Units named in $@ exist on the host (list-unit-files finds
# them); every invocation is logged so a test can assert what was enabled or
# started - and what was not. FAIL_ENABLE=1 makes every enable fail.
mock_host_units() {
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    printf '%s\n' "$@" > "$BATS_TEST_TMPDIR/units"
    cat > "$BATS_TEST_TMPDIR/bin/systemctl" <<EOF
#!/bin/sh
echo "\$@" >> "$SYSTEMCTL_LOG"
if [ "\$1" = "list-unit-files" ]; then
    grep -qx "\${2%.service}" "$BATS_TEST_TMPDIR/units" || exit 1
fi
[ "\$1" = "enable" ] && [ -n "\${FAIL_ENABLE:-}" ] && exit 1
exit 0
EOF
    chmod +x "$BATS_TEST_TMPDIR/bin/systemctl"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
}

# An init script that records being run, so "was it started" is a fact.
write_init_script() {
    local path="$MOCK_ROOT/etc/init.d/$1"
    cat > "$path" <<EOF
#!/bin/sh
echo "$1 \$1" >> "$START_LOG"
EOF
    # Disabled the way the installer leaves it.
    chmod a-x "$path"
    echo "$path"
}

# Drive the shipped entry points in main()'s order.
run_restore() {
    bash -c '
        log_info(){ :; }
        log_warn(){ :; }
        log_success(){ :; }
        log_error(){ :; }
        . "$BUNDLE" 2>/dev/null
        platform=pi
        INIT_SYSTEM=systemd
        SUDO=""
        AD5M_FIRMWARE=""
        PREVIOUS_UI_SCRIPT=""
        reenable_disabled_services
        reenable_previous_ui
    '
}

# --- the record is what comes back ---

# Enabled but not started, a stock screen stays dark until the next boot. A
# compositor is only re-enabled: the UI service that runs it is what starts.
@test "restore: each recorded unit is enabled, and only one UI is started" {
    local name record units enabled started u
    while IFS='|' read -r name record units enabled started; do
        printf "$record" > "$STATE_FILE"
        mock_host_units $units
        : > "$SYSTEMCTL_LOG"
        run run_restore
        [ "$status" -eq 0 ] || { echo "row: $name: $output"; return 1; }
        for u in $enabled; do
            grep -qx "enable $u" "$SYSTEMCTL_LOG" || { echo "row: $name: $u not enabled"; return 1; }
        done
        [ "$(sed -n 's/^start //p' "$SYSTEMCTL_LOG")" = "$started" ] ||
            { echo "row: $name: started $(grep '^start' "$SYSTEMCTL_LOG")"; return 1; }
    done <<'ROWS'
KlipperScreen|systemd:KlipperScreen\n|KlipperScreen|KlipperScreen|KlipperScreen
QIDI stock screen|systemd:qidi-client.service\n|qidi-client|qidi-client.service|qidi-client.service
compositor|systemd:cage@tty1\nsystemd:KlipperScreen\n|KlipperScreen cage@tty1|cage@tty1 KlipperScreen|KlipperScreen
two UIs|systemd:KlipperScreen\nsystemd:FeatherScreen\n|KlipperScreen FeatherScreen|KlipperScreen FeatherScreen|KlipperScreen
ROWS
}

@test "restore: a UI the record does not name stays off" {
    printf 'systemd:cage@tty1\n' > "$STATE_FILE"
    mock_host_units KlipperScreen cage@tty1
    run run_restore
    [ "$status" -eq 0 ]
    refute_grep "KlipperScreen" "$SYSTEMCTL_LOG"
}

@test "a failed enable is reported with the command that fixes it, with or without a record" {
    export FAIL_ENABLE=1
    local unit
    for unit in qidi-client.service makerbase-client; do
        echo "row: $unit"
        rm -f "$STATE_FILE"
        [ "$unit" = makerbase-client ] || printf 'systemd:%s\n' "$unit" > "$STATE_FILE"
        mock_host_units "${unit%.service}"
        run run_restore
        [ "$status" -eq 0 ]
        contains "[WARN] Could not re-enable $unit" "$output"
        contains "sudo systemctl enable --now $unit" "$output"
    done
}

# --- recorded init scripts, and what must never be run as one ---

# The record also carries stock client executables that take no `start`.
@test "restore: a recorded UI init script is started, a bare binary or xorg only gets +x" {
    local bin="$MOCK_ROOT/home/sovol/printer_data/build/mksclient" ui xorg
    ui="$(write_init_script S80featherscreen)"
    xorg="$(write_init_script S40xorg)"
    printf '#!/bin/sh\necho "mksclient $*" >> "%s"\n' "$START_LOG" > "$bin"
    chmod a-x "$bin"
    printf 'sysv-chmod:%s\n' "$ui" "$bin" "$xorg" > "$STATE_FILE"
    mock_host_units
    run run_restore
    [ "$status" -eq 0 ]
    [ -x "$ui" ]
    [ -x "$bin" ]
    [ -x "$xorg" ]
    [ "$(cat "$START_LOG")" = "S80featherscreen start" ]
}

# --- no record: the host scan is still the fallback ---

# With no record the scan guesses, and it puts back one screen: two would fight
# over the display at the next boot.
@test "fallback: with no state file the host scan restores exactly one UI" {
    local name units scripts want
    while IFS='|' read -r name units scripts want; do
        rm -rf "$STATE_FILE" "$MOCK_ROOT"/etc/init.d/* "$START_LOG"
        : > "$SYSTEMCTL_LOG"
        local s
        for s in $scripts; do write_init_script "$s" >/dev/null; done
        mock_host_units $units
        run run_restore
        [ "$status" -eq 0 ] || { echo "row: $name: $output"; return 1; }
        local got
        got=$( { sed -n 's/^start //p' "$SYSTEMCTL_LOG"; sed -n 's/ start$//p' "$START_LOG" 2>/dev/null; } | tr '\n' ' ')
        [ "$got" = "$want " ] || { echo "row: $name: started '$got', want '$want'"; return 1; }
        [ "$(grep -c '^enable ' "$SYSTEMCTL_LOG")" -le 1 ] || { echo "row: $name: two units enabled"; return 1; }
    done <<'ROWS'
KlipperScreen|KlipperScreen||KlipperScreen
QIDI stock screen|qidi-client||qidi-client
init script||S80featherscreen|S80featherscreen
two units|FeatherScreen KlipperScreen||FeatherScreen
two init scripts||S50guppyscreen S80featherscreen|S50guppyscreen
ROWS
    [ ! -x "$MOCK_ROOT/etc/init.d/S80featherscreen" ]
}

@test "fallback: an empty record is a record, not a missing one" {
    # The install disabled nothing, so there is nothing to put back. Falling
    # through to the scan here is what would resurrect the user's own choice.
    : > "$STATE_FILE"
    mock_host_units KlipperScreen

    run run_restore
    [ "$status" -eq 0 ]

    refute_grep "KlipperScreen" "$SYSTEMCTL_LOG"
}

# --- the handoff itself ---

# --- install.sh --uninstall: the documented door restores the same way ---

# install.sh --uninstall's uninstall(), with the steps around the restore
# stubbed or pointed into the sandbox. The ledger replay, the restore and the
# closing summary are the real code. Extra shell text in $1 runs before it.
# install.sh puts the system bin directories ahead of PATH, where they would
# outrank the mock systemctl, so the copy under test drops that prefix.
run_module_uninstall() {
    local installer="$BATS_TEST_TMPDIR/install_under_test.sh"
    sed -e "s|/etc/init\.d|$MOCK_ROOT/etc/init.d|g" \
        -e "s|/usr/bin/update-cosmos|$MOCK_ROOT/usr/bin/update-cosmos|g" \
        -e "s|/mnt/UDISK|$MOCK_ROOT/mnt/UDISK|g" \
        -e "s|/usr/sbin:/usr/bin:/sbin:/bin:||" \
        "$INSTALL_BUNDLE" \
        | sed -e '/^case "\${0##\*\/}" in$/,+2d' -e '/^main "\$@"$/d' > "$installer"
    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var/lib/helixscreen"
    INSTALLER="$installer" EXTRA="${1:-}" bash -c '
        . "$INSTALLER" 2>/dev/null
        SUDO=""
        AD5M_FIRMWARE=""
        PREVIOUS_UI_SCRIPT=""
        HOST_OWNS_COMPETING_UIS=0
        detect_init_system() { INIT_SYSTEM=systemd; }
        remove_update_manager_section() { :; }
        remove_moonraker_asvc() { :; }
        remove_moonraker_plugin() { :; }
        find_moonraker_conf() { return 1; }
        remove_first_boot_unit() { :; }
        uninstall_qidi_3mf_thumbs() { :; }
        remove_permission_rules() { :; }
        kill_process_by_name() { return 1; }
        uninstall_camera_k2() { :; }
        remove_remote_screen_route() { :; }
        undo_klipper_includes() { :; }
        undo_seeded_settings() { :; }
        remove_state_file() { :; }
        helix_install_dirs_for_run() { echo "$INSTALL_DIR"; }
        helix_state_sweep_paths() { :; }
        helix_state_prune_empty_roots() { :; }
        remove_config_symlink() { :; }
        clean_helix_state_dirs() { :; }
        remove_legacy_moonraker_block() { :; }
        _log_write() { :; }
        rm() {
            for _rm_arg in "$@"; do
                case "$_rm_arg" in
                    -*|"$BATS_TEST_TMPDIR"/*) ;;
                    *) return 0 ;;
                esac
            done
            command rm "$@"
        }
        eval "$EXTRA"
        uninstall pi
    ' 2>&1
}

@test "install.sh --uninstall: a recorded unit is enabled, started and named" {
    printf 'systemd-dropin:KlipperScreen.service\n' > "$STATE_FILE"
    mock_host_units KlipperScreen
    run run_module_uninstall
    [ "$status" -eq 0 ]
    grep -q "^enable KlipperScreen.service$" "$SYSTEMCTL_LOG"
    grep -q "^start KlipperScreen.service$" "$SYSTEMCTL_LOG"
    contains "KlipperScreen.service" "$output"
    lacks "No previous UI found" "$output"
}

@test "install.sh --uninstall: the host scan runs only without a record" {
    printf 'systemd:cage@tty1\n' > "$STATE_FILE"
    mock_host_units KlipperScreen cage@tty1
    run run_module_uninstall
    [ "$status" -eq 0 ]
    refute_grep "KlipperScreen" "$SYSTEMCTL_LOG"
    rm -f "$STATE_FILE"
    run run_module_uninstall
    [ "$status" -eq 0 ]
    grep -q "^enable KlipperScreen$" "$SYSTEMCTL_LOG"
    grep -q "^start KlipperScreen$" "$SYSTEMCTL_LOG"
}

# The sentinel keeps helixscreen-update.service from firing mid-removal, and the
# updater section must be gone before anything it could update.
@test "install.sh --uninstall drops the sentinel and the updater section before removing the tree" {
    export ORDER="$BATS_TEST_TMPDIR/order"
    mock_host_units
    run run_module_uninstall '
        sentinel() { [ -f "$HELIX_STATE_VAR_LIB/.uninstalling" ] && echo "+sentinel"; }
        remove_update_manager_section() { echo "section $(sentinel)" >> "$ORDER"; }
        uninstall_qidi_3mf_thumbs() { echo thumbs >> "$ORDER"; }
        rm() {
            case "$*" in "-rf $INSTALL_DIR") echo "tree $(sentinel)" >> "$ORDER" ;; esac
            command rm "$@"
        }'
    [ "$status" -eq 0 ]
    [ "$(cat "$ORDER")" = "section +sentinel
thumbs
tree +sentinel" ] || fail "order: $(cat "$ORDER")"
}

@test "no scan on a host whose mod owns its screen UIs" {
    local host
    rm -f "$STATE_FILE"
    mock_host_units KlipperScreen
    for host in HOST_OWNS_COMPETING_UIS=1 AD5M_FIRMWARE=zmod; do
        echo "row: $host"
        run run_module_uninstall "$host"
        [ "$status" -eq 0 ]
        refute_grep "KlipperScreen" "$SYSTEMCTL_LOG"
    done
}
