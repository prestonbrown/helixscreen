#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The install-dir ledgers the uninstaller reads (camera migration, Klipper
# includes, settings seeds, K2 camera marker) must live in printer_data and be
# symlinked from the install dir, so Moonraker's type:web rmtree of the install
# dir cannot delete them. A ledger that was never written must stay absent: an
# empty seeded marker would read as "migrated". The same restore writes the
# Klipper recovery helper (bin/helix-recover.sh) back from the payload's table.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
RESTORE="$WORKTREE_ROOT/config/restore-user-config.sh"
LEDGERS=".webcams_backup.json .camera_migrated .klipper_includes .k2cam_webcam_disabled .seeded_settings"


setup() {
    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    load helpers

    SUDO=""
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"
    INSTALL_DIR="$BATS_TEST_TMPDIR/helixscreen"
    IDIR="$INSTALL_DIR"
    PD="$KLIPPER_HOME/printer_data/config/helixscreen"
    mkdir -p "$KLIPPER_HOME/printer_data/config" "$INSTALL_DIR/config"

    # The real restore code, defined without running it.
    HELIX_RESTORE_LIB_ONLY=1 . "$RESTORE"
    IDIR="$INSTALL_DIR"
    # Skip the user-home probing: point it at the sandbox.
    discover_pd_helix() { printf '%s' "$PD"; }
}

write_ledgers() {
    local f
    for f in $LEDGERS; do echo "content-of-$f" > "$INSTALL_DIR/config/$f"; done
}

# What Moonraker leaves behind: a fresh tree holding only what the zip ships.
simulate_web_update() {
    rm -rf "$INSTALL_DIR"
    mkdir -p "$INSTALL_DIR/config"
    echo '{"config_version":0}' > "$INSTALL_DIR/config/settings.json"
}

# The first restore meets real ledgers, as after an update from a release that
# kept them in the install dir.
@test "ledgers move to printer_data, survive a web update and are relinked" {
    local way f
    for way in setup_config_symlink restore_config_symlinks; do
        rm -rf "$PD" "$INSTALL_DIR"
        mkdir -p "$PD" "$INSTALL_DIR/config"
        write_ledgers
        "$way"
        for f in $LEDGERS; do
            [ -L "$INSTALL_DIR/config/$f" ] && [ "$(cat "$PD/$f")" = "content-of-$f" ] ||
                { echo "row: $way: $f not moved"; return 1; }
        done
        simulate_web_update
        restore_config_symlinks
        for f in $LEDGERS; do
            [ -L "$INSTALL_DIR/config/$f" ] && [ "$(cat "$INSTALL_DIR/config/$f")" = "content-of-$f" ] ||
                { echo "row: $way: $f lost"; return 1; }
        done
    done
}

@test "a ledger that was never written stays absent" {
    echo '{}' > "$INSTALL_DIR/config/settings.json"
    setup_config_symlink
    simulate_web_update
    restore_config_symlinks
    for f in $LEDGERS; do
        echo "row: $f"
        [ ! -e "$INSTALL_DIR/config/$f" ]
        [ ! -L "$INSTALL_DIR/config/$f" ]
        [ ! -e "$PD/$f" ]
    done
}

@test "remove_state_file deletes the printer_data target as well as the link" {
    write_ledgers
    setup_config_symlink
    remove_state_file "$INSTALL_DIR/config/.camera_migrated"
    [ ! -e "$INSTALL_DIR/config/.camera_migrated" ]
    [ ! -e "$PD/.camera_migrated" ]
    [ -f "$PD/.klipper_includes" ]
}

@test "the installer and the restore script list the same user config files and dirs" {
    local a b
    a="$(grep '^HELIX_USER_CONFIG_FILES=' "$WORKTREE_ROOT/scripts/lib/installer/platform.sh")"
    b="$(grep '^HELIX_USER_CONFIG_FILES=' "$RESTORE")"
    [ -n "$a" ]
    [ "$a" = "$b" ]
    a="$(grep '^HELIX_USER_CONFIG_DIRS=' "$WORKTREE_ROOT/scripts/lib/installer/platform.sh")"
    b="$(grep '^HELIX_USER_CONFIG_DIRS=' "$RESTORE")"
    [ -n "$a" ]
    [ "$a" = "$b" ]
}

# --- platform/hooks.sh ---

hooks_fixture() {
    mkdir -p "$INSTALL_DIR/assets/config/platform" "$INSTALL_DIR/platform"
    echo '# k1 hooks' > "$INSTALL_DIR/assets/config/platform/hooks-k1.sh"
    echo '# k1 hooks' > "$INSTALL_DIR/platform/hooks.sh"
}

@test "deploy_platform_hooks records the hook key as a relocatable ledger" {
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    hooks_fixture
    rm -f "$INSTALL_DIR/platform/hooks.sh"
    deploy_platform_hooks "$INSTALL_DIR" k1
    [ -s "$INSTALL_DIR/platform/hooks.sh" ]
    [ "$(cat "$INSTALL_DIR/config/.platform_hook")" = "k1" ]
    setup_config_symlink
    [ -L "$INSTALL_DIR/config/.platform_hook" ]
    [ "$(cat "$PD/.platform_hook")" = "k1" ]
}

@test "restore re-deploys platform/hooks.sh after a web update" {
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    hooks_fixture
    echo k1 > "$INSTALL_DIR/config/.platform_hook"
    setup_config_symlink
    simulate_web_update
    mkdir -p "$INSTALL_DIR/assets/config/platform"
    echo '# k1 hooks' > "$INSTALL_DIR/assets/config/platform/hooks-k1.sh"
    [ ! -e "$INSTALL_DIR/platform/hooks.sh" ]
    restore_config_symlinks
    restore_platform_hooks
    [ -x "$INSTALL_DIR/platform/hooks.sh" ]
    [ "$(cat "$INSTALL_DIR/platform/hooks.sh")" = "# k1 hooks" ]
}

@test "restore leaves an existing hooks file alone and ignores a hostile key" {
    hooks_fixture
    echo '# custom' > "$INSTALL_DIR/platform/hooks.sh"
    echo k1 > "$INSTALL_DIR/config/.platform_hook"
    restore_platform_hooks
    [ "$(cat "$INSTALL_DIR/platform/hooks.sh")" = "# custom" ]
    rm "$INSTALL_DIR/platform/hooks.sh"
    echo '../../etc/x' > "$INSTALL_DIR/config/.platform_hook"
    restore_platform_hooks
    [ ! -e "$INSTALL_DIR/platform/hooks.sh" ]
}

@test "a restore deploys no hooks without a recorded key, and no recovery helper where none is needed" {
    hooks_fixture
    rm "$INSTALL_DIR/platform/hooks.sh"
    restore_platform_hooks
    [ ! -e "$INSTALL_DIR/platform/hooks.sh" ]
    cp "$WORKTREE_ROOT/assets/config/platform/klipper-recovery.sh" "$INSTALL_DIR/assets/config/platform/"
    echo pi > "$INSTALL_DIR/config/.platform_hook"
    restore_recovery_script
    [ ! -e "$INSTALL_DIR/bin/helix-recover.sh" ]
}

# --- SysV and procd: no systemd unit, restore runs from the init script ---

# The shipped init script's `start`, against this install, with every path it
# writes outside it moved into the sandbox. The daemon is a stand-in.
run_init_start() {
    local init="$BATS_TEST_TMPDIR/S99helixscreen" run_dir="$BATS_TEST_TMPDIR/run"
    mkdir -p "$INSTALL_DIR/bin"
    printf '#!/bin/sh\nexec sleep 5\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    sed -e "s|^DAEMON_DIR=\"/opt/helixscreen\"|DAEMON_DIR=\"$INSTALL_DIR\"|" \
        -e "s|^HELIX_PD_HELIX=\"\"|HELIX_PD_HELIX=\"$PD\"|" \
        -e "s|/var/lib/helixscreen|$BATS_TEST_TMPDIR/var-lib|g" \
        -e "s|/var/run|$run_dir|g" -e "s|/var/log|$BATS_TEST_TMPDIR/var-log|g" \
        -e 's|/usr/sbin:/usr/bin:/sbin:/bin:||' \
        "$WORKTREE_ROOT/config/helixscreen.init" > "$init"
    mock_command_script "pidof" 'exit 1'
    HOME="$BATS_TEST_TMPDIR/home" TMPDIR="$BATS_TEST_TMPDIR" run sh "$init" start
    [ ! -f "$run_dir/helixscreen.pid" ] || kill "$(cat "$run_dir/helixscreen.pid")" 2>/dev/null || true
}

@test "a SysV web update (no systemd unit) gets env, themes, ledgers and hooks back as the init script runs it" {
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    mkdir -p "$INSTALL_DIR/assets/config/platform" "$INSTALL_DIR/config/themes" "$PD"
    echo '# k1 hooks' > "$INSTALL_DIR/assets/config/platform/hooks-k1.sh"
    echo 'HELIX_X=1' > "$INSTALL_DIR/config/helixscreen.env"
    echo mine > "$INSTALL_DIR/config/themes/mine.json"
    write_ledgers
    deploy_platform_hooks "$INSTALL_DIR" k1
    setup_config_symlink
    [ -L "$INSTALL_DIR/config/themes" ]
    simulate_web_update
    echo 'HELIX_X=default' > "$INSTALL_DIR/config/helixscreen.env"
    mkdir -p "$INSTALL_DIR/config/themes" "$INSTALL_DIR/assets/config/platform"
    echo shipped > "$INSTALL_DIR/config/themes/shipped.json"
    # The restored hooks say so when the init script sources them.
    echo ': > "$BATS_TEST_TMPDIR/hooks_sourced"' > "$INSTALL_DIR/assets/config/platform/hooks-k1.sh"
    cp "$RESTORE" "$INSTALL_DIR/config/restore-user-config.sh"
    run_init_start
    [ "$status" -eq 0 ] || fail "init start: $output"
    [ -e "$BATS_TEST_TMPDIR/hooks_sourced" ] || fail "hooks were not back before the init script read them"
    [ -L "$INSTALL_DIR/config/helixscreen.env" ]
    [ "$(cat "$INSTALL_DIR/config/helixscreen.env")" = "HELIX_X=1" ]
    [ -L "$INSTALL_DIR/config/themes" ]
    [ -f "$INSTALL_DIR/config/themes/mine.json" ]
    [ -f "$INSTALL_DIR/config/themes/shipped.json" ]
    [ -L "$INSTALL_DIR/config/.camera_migrated" ]
    [ -x "$INSTALL_DIR/platform/hooks.sh" ]
}

@test "a web update gets the Klipper recovery helper back, executable" {
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    unset _HELIX_RECOVERY_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/recovery.sh"
    ship_payload() {
        mkdir -p "$INSTALL_DIR/assets/config/platform"
        cp "$WORKTREE_ROOT/assets/config/platform/hooks-k1.sh" \
            "$WORKTREE_ROOT/assets/config/platform/klipper-recovery.sh" \
            "$INSTALL_DIR/assets/config/platform/"
        cp "$RESTORE" "$INSTALL_DIR/config/restore-user-config.sh"
    }
    ship_payload
    deploy_platform_hooks "$INSTALL_DIR" k1
    install_recovery_script "$INSTALL_DIR" k1
    setup_config_symlink
    local installed
    installed=$(cat "$INSTALL_DIR/bin/helix-recover.sh")

    # Moonraker: rmtree, then a zip holding the scripts and the templates.
    simulate_web_update
    ship_payload
    [ ! -e "$INSTALL_DIR/bin/helix-recover.sh" ]

    HELIX_PD_HELIX_DIR="$PD" run sh "$INSTALL_DIR/config/restore-user-config.sh"
    [ "$status" -eq 0 ]
    [ -x "$INSTALL_DIR/bin/helix-recover.sh" ]
    [ "$(cat "$INSTALL_DIR/bin/helix-recover.sh")" = "$installed" ]
}

@test "a standalone run touches only the printer_data it was pointed at" {
    mkdir -p "$PD"
    echo mine > "$INSTALL_DIR/config/.camera_migrated"
    cp "$RESTORE" "$INSTALL_DIR/config/restore-user-config.sh"
    find "$BATS_TEST_TMPDIR" | LC_ALL=C sort > "$BATS_TEST_TMPDIR/before.list"

    HELIX_PD_HELIX_DIR="$PD" run sh "$INSTALL_DIR/config/restore-user-config.sh"
    [ "$status" -eq 0 ]

    # It ran: the real ledger moved into the sandbox and was linked back.
    [ "$(cat "$PD/.camera_migrated")" = "mine" ]
    [ -L "$INSTALL_DIR/config/.camera_migrated" ]
    # Every new path is inside the install dir or the printer_data it was given.
    find "$BATS_TEST_TMPDIR" -not -name '*.list' | LC_ALL=C sort > "$BATS_TEST_TMPDIR/after.list"
    run env LC_ALL=C comm -13 "$BATS_TEST_TMPDIR/before.list" "$BATS_TEST_TMPDIR/after.list"
    [ "$status" -eq 0 ]
    run sh -c 'printf "%s\n" "$1" | grep -v -e "^$2/" -e "^$3/"' _ "$output" "$INSTALL_DIR" "$PD"
    [ -z "$output" ]
}

# --- pending_remap.json on an install only Moonraker updates ---

@test "a restore links pending_remap.json, moving a real one and else creating it empty" {
    local start empty='{}'
    for start in "" '{"printers":{"p":{}}}'; do
        rm -rf "$PD" "$INSTALL_DIR/config/pending_remap.json"
        mkdir -p "$PD"
        [ -z "$start" ] || echo "$start" > "$INSTALL_DIR/config/pending_remap.json"
        restore_config_symlinks
        [ -L "$INSTALL_DIR/config/pending_remap.json" ] && [ "$(cat "$PD/pending_remap.json")" = "${start:-$empty}" ] ||
            { echo "row: '$start': $(cat "$PD/pending_remap.json" 2>&1)"; return 1; }
    done
}

# --- where printer_data is ---

@test "a recorded printer_data wins over scanning" {
    mkdir -p "$BATS_TEST_TMPDIR/elsewhere"
    HELIX_PD_HELIX_DIR="$BATS_TEST_TMPDIR/elsewhere"
    unset -f discover_pd_helix
    HELIX_RESTORE_LIB_ONLY=1 . "$RESTORE"
    [ "$(discover_pd_helix)" = "$BATS_TEST_TMPDIR/elsewhere" ]
}

@test "the installer writes the resolved printer_data into the init script" {
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    local init="$BATS_TEST_TMPDIR/S99helixscreen"
    printf 'DAEMON_DIR="/opt/helixscreen"\nHELIX_PD_HELIX=""  # Updated by installer\n' > "$init"
    _set_init_script_pd_helix "$init"
    grep -qx "HELIX_PD_HELIX=\"$PD\"" "$init"
}

@test "the unit records printer_data and the update script's templating carries it across" {
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    local pd_odd="$BATS_TEST_TMPDIR/we&ird|dir/printer_data/config/helixscreen"
    local installed="$BATS_TEST_TMPDIR/installed.service" refreshed="$BATS_TEST_TMPDIR/refreshed.service"

    # What the installer wrote into the installed unit.
    cp "$WORKTREE_ROOT/config/helixscreen.service" "$installed"
    _sed_inplace "s|@@HELIX_PD_HELIX@@|$(sed_escape_replacement "$pd_odd")|g" "$installed"
    grep -qF "# HELIX_PD_HELIX=$pd_odd" "$installed"

    # What the update script reads back and re-templates from the fresh unit.
    local script="$WORKTREE_ROOT/config/refresh-service-units.sh"
    eval "$(grep '^PD_HELIX_' "$script" | sed 's|"\$DEST"|"$installed"|')"
    eval "$(awk '/^template_unit\(\) \{/{on=1} on{print} on&&/^}/{exit}' "$script")"
    [ "$PD_HELIX_VAL" = "$pd_odd" ]
    USER_VAL=pi GROUP_VAL=pi IDIR="$INSTALL_DIR" PDIR="$(dirname "$INSTALL_DIR")"
    template_unit "$WORKTREE_ROOT/config/helixscreen.service" "$refreshed"
    grep -qF "# HELIX_PD_HELIX=$pd_odd" "$refreshed"
    ! grep -q '@@HELIX_PD_HELIX@@' "$refreshed"
}

@test "init-script values with shell and sed metacharacters survive the installer's sed" {
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    local init="$BATS_TEST_TMPDIR/init" odd='/opt/a&b|c"d$e`f\g'
    printf 'DAEMON_DIR="/opt/helixscreen"\nHELIX_PD_HELIX=""\n' > "$init"
    _sed_inplace "s|DAEMON_DIR=.*|DAEMON_DIR=\"$(_init_assignment_value "$odd")\"|" "$init"
    ( . "$init"; [ "$DAEMON_DIR" = "$odd" ] )
}

# --- a template init script run in place ---

@test "a template init script run from inside an install dir adopts that dir" {
    local root="$BATS_TEST_TMPDIR/custom/helixscreen"
    mkdir -p "$root/bin" "$root/config"
    printf '#!/bin/sh\nexit 0\n' > "$root/bin/helix-screen"; chmod +x "$root/bin/helix-screen"
    cp "$WORKTREE_ROOT/config/helixscreen.init" "$root/config/helixscreen.init"
    # The template names /opt/helixscreen, which has no binary here.
    [ ! -x /opt/helixscreen/bin/helix-screen ]
    # An unknown action reaches the usage line only when the script went on
    # past its binary check.
    run sh "$root/config/helixscreen.init" noop
    echo "$output" | grep -q "^Usage:"
}

@test "the same template run where no install dir holds a binary exits silently" {
    local root="$BATS_TEST_TMPDIR/empty/helixscreen"
    mkdir -p "$root/config"
    cp "$WORKTREE_ROOT/config/helixscreen.init" "$root/config/helixscreen.init"
    run sh "$root/config/helixscreen.init" noop
    [ -z "$output" ]
}

# --- a real file that differs from its printer_data copy ---

# $1 name  $2 real content  $3 pd content  $4 after | before
# "after": the real file was written after the zip was extracted (newer than
# release_info.json); "before": it is the packaged copy.
real_vs_pd() {
    mkdir -p "$PD"
    printf '%s' "$3" > "$PD/$1"
    printf '%s' "$2" > "$INSTALL_DIR/config/$1"
    echo '{}' > "$INSTALL_DIR/release_info.json"
    touch -d '2026-03-01 00:00:00' "$INSTALL_DIR/release_info.json"
    if [ "$4" = after ]; then
        touch -d '2026-06-01 00:00:00' "$INSTALL_DIR/config/$1"
    else
        touch -d '2026-01-01 00:00:00' "$INSTALL_DIR/config/$1"
    fi
    restore_config_symlinks
}

@test "printer_data always wins; a fresh-preset settings.json written after the update is kept aside" {
    real_vs_pd settings.json '{"config_version":9,"wizard_completed":false}' '{"config_version":6,"wizard_completed":true}' after
    [ -L "$INSTALL_DIR/config/settings.json" ]
    [ "$(cat "$PD/settings.json")" = '{"config_version":6,"wizard_completed":true}' ]
    [ "$(cat "$PD/settings.json.pre-restore")" = '{"config_version":9,"wizard_completed":false}' ]
}

@test "a packaged copy older than the release is dropped without a copy" {
    HELIX_PD_HELIX_DIR="$PD"
    real_vs_pd helixscreen.env 'HELIX_X=default' 'HELIX_X=mine' before
    [ -L "$INSTALL_DIR/config/helixscreen.env" ]
    [ "$(cat "$PD/helixscreen.env")" = 'HELIX_X=mine' ]
    [ ! -e "$PD/helixscreen.env.pre-restore" ]
}

@test "into a dir the scan found, an older copy is still kept aside, since its age may lie" {
    unset HELIX_PD_HELIX_DIR
    real_vs_pd helixscreen.env 'HELIX_X=default' 'HELIX_X=mine' before
    [ -L "$INSTALL_DIR/config/helixscreen.env" ]
    [ "$(cat "$PD/helixscreen.env.pre-restore")" = 'HELIX_X=default' ]
}

# In each row the install dir's file is newer than the release, so it differs
# from the printer_data copy either by a user's edit or not at all.
@test "a restore keeps a pre-restore copy of a differing file, rotating old ones, and relinks regardless" {
    local name old real cp_fails want
    while IFS='|' read -r name old real cp_fails want; do
        rm -rf "$PD" "$INSTALL_DIR/config/helixscreen.env"
        mkdir -p "$PD"
        [ -z "$old" ] || echo "$old" > "$PD/helixscreen.env.pre-restore"
        [ -z "$cp_fails" ] || cp() { return 1; }
        real_vs_pd helixscreen.env "$real" 'HELIX_X=mine' after
        unset -f cp
        [ -L "$INSTALL_DIR/config/helixscreen.env" ] && [ "$(cat "$INSTALL_DIR/config/helixscreen.env")" = "HELIX_X=mine" ] ||
            { echo "row: $name: not relinked"; return 1; }
        [ "$(grep -h . "$PD"/helixscreen.env.pre-restore* 2>/dev/null | tr '\n' ' ')" = "$want" ] ||
            { echo "row: $name: copies are '$(cat "$PD"/helixscreen.env.pre-restore* 2>/dev/null)'"; return 1; }
    done <<'ROWS'
rotated|first|HELIX_X=second||HELIX_X=second first 
identical||HELIX_X=mine||
copy cannot be saved||HELIX_X=second|yes|
ROWS
}

@test "a ledger present in both places is merged line by line into printer_data" {
    real_vs_pd .disabled_services $'b\nc\n' $'a\nb\n' after
    [ -L "$INSTALL_DIR/config/.disabled_services" ]
    [ "$(cat "$PD/.disabled_services")" = $'a\nb\nc' ]
}

@test "a JSON ledger is a snapshot: printer_data keeps it" {
    real_vs_pd .webcams_backup.json '[{"n":2}]' '[{"n":1}]' after
    [ "$(cat "$PD/.webcams_backup.json")" = '[{"n":1}]' ]
}

# --- uninstall finds the printer_data copy ---

@test "a ledger is read from the install dir, else printer_data, where the uninstall removes it" {
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
    mkdir -p "$PD"
    echo x > "$PD/.seeded_settings"
    [ "$(_ledger_path .seeded_settings)" = "$PD/.seeded_settings" ]
    echo y > "$INSTALL_DIR/config/.seeded_settings"
    [ "$(_ledger_path .seeded_settings)" = "$INSTALL_DIR/config/.seeded_settings" ]
    [ "$(_ledger_path .never_written)" = "$INSTALL_DIR/config/.never_written" ]
    echo snippet > "$BATS_TEST_TMPDIR/snippet.cfg"
    echo "cfg:$BATS_TEST_TMPDIR/snippet.cfg" > "$PD/.klipper_includes"
    undo_klipper_includes
    [ ! -e "$BATS_TEST_TMPDIR/snippet.cfg" ]
    [ ! -e "$PD/.klipper_includes" ]
}

# --- no record: whose printer_data is it? (prestonbrown/helixscreen#2350) ---

# Two printer_data dirs the scan can find, and the real discovery code.
use_scan() {
    unset HELIX_PD_HELIX_DIR
    OTHER="$BATS_TEST_TMPDIR/other/printer_data/config/helixscreen"
    OWN="$BATS_TEST_TMPDIR/own/printer_data/config/helixscreen"
    mkdir -p "$OTHER" "$OWN"
    echo '{"from":"other"}' > "$OTHER/settings.json"
    HELIX_PD_HELIX_CANDIDATES="$OTHER $OWN"
    unset -f discover_pd_helix
    HELIX_RESTORE_LIB_ONLY=1 . "$RESTORE"
    IDIR="$INSTALL_DIR"
    echo '{}' > "$INSTALL_DIR/release_info.json"
    touch -d '@1000000000' "$INSTALL_DIR/release_info.json"
}

@test "with no record, an install on its own settings.json keeps it and says why" {
    use_scan
    echo '{"from":"own"}' > "$INSTALL_DIR/config/settings.json"
    touch -d '@1000000500' "$INSTALL_DIR/config/settings.json"

    run discover_pd_helix
    [ "$status" -eq 0 ]
    [ -z "$(discover_pd_helix 2>/dev/null)" ]
    contains "has its own settings.json" "$output"

    restore_config_symlinks 2>/dev/null
    [ ! -L "$INSTALL_DIR/config/settings.json" ]
    grep -q '"own"' "$INSTALL_DIR/config/settings.json"
    [ ! -e "$INSTALL_DIR/config/settings.json.pre-restore" ]
}

# The linked dir wins over the first one found. A config/ with only the release's
# defaults links nowhere, so the first one found serves.
@test "with no record, config/'s own link picks printer_data, else the first one found" {
    local linked want
    for linked in yes no; do
        rm -rf "$INSTALL_DIR/config/settings.json" "$BATS_TEST_TMPDIR/own" "$BATS_TEST_TMPDIR/other"
        use_scan
        if [ "$linked" = yes ]; then
            echo '{"from":"own"}' > "$OWN/settings.json"
            ln -s "$OWN/settings.json" "$INSTALL_DIR/config/settings.json"
            want="$OWN"
        else
            echo '{"config_version":0}' > "$INSTALL_DIR/config/settings.json"
            touch -d '@1000000000' "$INSTALL_DIR/config/settings.json"
            want="$OTHER"
        fi
        [ "$(discover_pd_helix 2>/dev/null)" = "$want" ] || { echo "row: linked=$linked"; return 1; }
    done
}

@test "a recorded printer_data that is gone is not replaced by one the scan finds" {
    use_scan
    HELIX_PD_HELIX_DIR="$BATS_TEST_TMPDIR/gone"
    run discover_pd_helix
    [ "$status" -eq 0 ]
    [ -z "$(discover_pd_helix 2>/dev/null)" ]
    contains "does not exist" "$output"
}
