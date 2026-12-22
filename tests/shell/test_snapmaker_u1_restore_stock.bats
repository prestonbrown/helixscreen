#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The boot delegate autostart writes over S99input-event-daemon keeps the stock
# screen reachable without SSH and without /userdata/helixscreen:
#   - a helixscreen-restore-stock file in Moonraker's config folder (created
#     from Mainsail/Fluidd, or by the Settings row) hands the display back at
#     boot, through the overlay copy of the uninstaller's restore, and
#     HelixScreen is not started;
#   - with no executable HelixScreen launcher, /usr/bin/gui is switched back on.
# The setup runs the real autostart against a mock rootfs with a package-shaped
# install dir, then boots the delegate it rendered.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOK="$WORKTREE_ROOT/assets/config/platform/hooks-snapmaker-u1.sh"

setup() {
    load helpers

    export MOCK_ROOT="$BATS_TEST_TMPDIR/u1"
    mkdir -p "$MOCK_ROOT/oem" "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/usr/bin"
    printf '#!/bin/sh\necho stock gui\n' > "$MOCK_ROOT/usr/bin/gui"
    chmod +x "$MOCK_ROOT/usr/bin/gui"
    printf '#!/bin/sh\n# STOCK input-event-daemon\nexit 0\n' > "$MOCK_ROOT/etc/init.d/S99input-event-daemon"
    chmod +x "$MOCK_ROOT/etc/init.d/S99input-event-daemon"

    # Package-shaped install where the delegate looks for it: the init script,
    # the platform hook under assets/, and scripts/u1_stock_ui.sh as the U1
    # package ships it (REL_SCRIPTS copies it flat into scripts/).
    DEPLOY_DIR="$MOCK_ROOT/userdata/helixscreen"
    mkdir -p "$DEPLOY_DIR/config" "$DEPLOY_DIR/scripts" "$DEPLOY_DIR/assets/config/platform" \
        "$DEPLOY_DIR/bin"
    export INIT_LOG="$BATS_TEST_TMPDIR/init.log"
    printf '#!/bin/sh\necho "$1" >> "%s"\n' "$INIT_LOG" > "$DEPLOY_DIR/config/helixscreen.init"
    printf '#!/bin/sh\nexit 0\n' > "$DEPLOY_DIR/bin/helix-screen"
    chmod +x "$DEPLOY_DIR/config/helixscreen.init" "$DEPLOY_DIR/bin/helix-screen"
    cp "$HOOK" "$DEPLOY_DIR/assets/config/platform/"
    cp "$WORKTREE_ROOT/scripts/lib/installer/u1_stock_ui.sh" "$DEPLOY_DIR/scripts/"

    export HELIX_U1_RESTORE_TRIGGER="$BATS_TEST_TMPDIR/config/helixscreen-restore-stock"
    export HELIX_U1_RESTORE_LOG="$BATS_TEST_TMPDIR/logs/helixscreen-restore-stock.log"
    mkdir -p "$(dirname "$HELIX_U1_RESTORE_TRIGGER")" "$(dirname "$HELIX_U1_RESTORE_LOG")"

    export LOGGER_LOG="$BATS_TEST_TMPDIR/logger.log"
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    printf '#!/bin/sh\necho "$*" >> "$LOGGER_LOG"\n' > "$BATS_TEST_TMPDIR/bin/logger"
    chmod +x "$BATS_TEST_TMPDIR/bin/logger"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"

    # Install: PAXX-shaped SSH (no S50dropbear), so the pre-flight passes.
    HELIX_SETUP_ROOT="$MOCK_ROOT" HELIX_DROPBEAR_INIT="$MOCK_ROOT/etc/init.d/S50dropbear" \
        bash "$WORKTREE_ROOT/scripts/snapmaker-u1-setup-autostart.sh" "$DEPLOY_DIR" >/dev/null
    [ ! -x "$MOCK_ROOT/usr/bin/gui" ] || fail "install did not disable gui"
    grep -q HelixScreen "$MOCK_ROOT/etc/init.d/S99input-event-daemon" || fail "delegate not installed"
    [ -f "$MOCK_ROOT/etc/helixscreen/u1_stock_ui.sh" ] || fail "restore not copied into the overlay"
}

# rcS runs the delegate with `start` at boot, rcK with `stop` at shutdown.
boot_delegate() {
    HELIX_U1_ROOT="$MOCK_ROOT" ${DELEGATE_SH:-sh} "$MOCK_ROOT/etc/init.d/S99input-event-daemon" "${1:-start}"
}

@test "u1 boot delegate: no trigger -> HelixScreen starts, stock screen stays off" {
    run boot_delegate
    [ "$status" -eq 0 ]
    [ "$(cat "$INIT_LOG")" = start ] || fail "init calls: $(cat "$INIT_LOG" 2>/dev/null)"
    [ ! -x "$MOCK_ROOT/usr/bin/gui" ]
}

@test "u1 boot delegate: trigger -> stock screen restored from the overlay copy, HelixScreen not started" {
    touch "$HELIX_U1_RESTORE_TRIGGER"

    run boot_delegate
    [ "$status" -eq 0 ]

    [ -x "$MOCK_ROOT/usr/bin/gui" ] || fail "gui not re-enabled"
    grep -q STOCK "$MOCK_ROOT/etc/init.d/S99input-event-daemon" || fail "launcher not restored"
    [ ! -e "$MOCK_ROOT/oem/.debug" ] || fail "our /oem/.debug left behind"
    [ ! -e "$MOCK_ROOT/etc/helixscreen" ] || fail "overlay copy of the restore left behind"
    [ ! -e "$HELIX_U1_RESTORE_TRIGGER" ] || fail "trigger left behind"
    lacks start "$(cat "$INIT_LOG" 2>/dev/null)"
    contains "Restore stock screen requested" "$(cat "$HELIX_U1_RESTORE_LOG")"
    contains "Re-enabling stock UI binary" "$(cat "$HELIX_U1_RESTORE_LOG")"
    contains "-t helixscreen" "$(cat "$LOGGER_LOG")"
}

@test "u1 boot delegate: a triggered restore with parts missing brings gui back and stays stock" {
    local missing
    for missing in userdata/helixscreen etc/helixscreen; do
        echo "row: $missing"
        rm -rf "$MOCK_ROOT" "$INIT_LOG"
        setup
        touch "$HELIX_U1_RESTORE_TRIGGER"
        rm -rf "$MOCK_ROOT/$missing"
        run boot_delegate
        [ "$status" -eq 0 ] && [ -x "$MOCK_ROOT/usr/bin/gui" ] || { echo "row: $missing: gui off: $output"; return 1; }
        lacks start "$(cat "$INIT_LOG" 2>/dev/null)"
        [ "$missing" != userdata/helixscreen ] || grep -q STOCK "$MOCK_ROOT/etc/init.d/S99input-event-daemon" ||
            { echo "row: $missing: launcher not restored"; return 1; }
        rm -f "$INIT_LOG"
        run boot_delegate
        [ "$status" -eq 0 ] && [ ! -e "$INIT_LOG" ] || { echo "row: $missing: next boot started HelixScreen"; return 1; }
    done
}

@test "u1 boot delegate: trigger at shutdown (stop) -> left for the next boot" {
    touch "$HELIX_U1_RESTORE_TRIGGER"

    run boot_delegate stop
    [ "$status" -eq 0 ]
    [ -e "$HELIX_U1_RESTORE_TRIGGER" ]
    [ ! -x "$MOCK_ROOT/usr/bin/gui" ]
    [ "$(cat "$INIT_LOG")" = stop ]
}

@test "u1 boot delegate: a trigger that cannot be removed -> no restore, HelixScreen starts" {
    mkdir -p "$HELIX_U1_RESTORE_TRIGGER/x"

    run boot_delegate
    [ "$status" -eq 0 ]
    [ ! -x "$MOCK_ROOT/usr/bin/gui" ]
    [ "$(cat "$INIT_LOG")" = start ]
    contains "cannot be removed" "$(cat "$HELIX_U1_RESTORE_LOG")"
}

@test "u1 boot delegate: a broken HelixScreen install switches the stock screen back on" {
    local how init="$MOCK_ROOT/userdata/helixscreen/config/helixscreen.init" says
    for how in "no directory" "not executable" "no binary" "start fails"; do
        echo "row: $how"
        rm -rf "$MOCK_ROOT" "$INIT_LOG" "$HELIX_U1_RESTORE_LOG"
        setup
        says=""
        case $how in
            "no directory") rm -rf "$MOCK_ROOT/userdata/helixscreen"; says="No usable HelixScreen launcher found" ;;
            "not executable") chmod a-x "$init" ;;
            "no binary")
                cp "$WORKTREE_ROOT/config/helixscreen.init" "$init"
                chmod +x "$init"
                rm -f "$MOCK_ROOT/userdata/helixscreen/bin/helix-screen" ;;
            "start fails")
                printf '#!/bin/sh\necho "$1" >> "%s"\nexit 1\n' "$INIT_LOG" > "$init"
                says="HelixScreen failed to start" ;;
        esac
        run boot_delegate
        [ "$status" -eq 0 ] && [ -x "$MOCK_ROOT/usr/bin/gui" ] || { echo "row: $how: gui off: $output"; return 1; }
        [ -z "$says" ] || contains "$says" "$(cat "$HELIX_U1_RESTORE_LOG")"
        [ "$how" != "not executable" ] || [ ! -e "$INIT_LOG" ] || { echo "row: $how: init ran"; return 1; }
        [ "$how" != "start fails" ] || [ "$(cat "$INIT_LOG")" = start ] || { echo "row: $how"; return 1; }
    done
}

# The Settings row is offered only where the app sees the trigger path.
pre_start_exports() {
    bash -c '
        . "'"$HOOK"'"
        ensure_lmd_running() { :; }
        ensure_wifi_associated() { :; }
        ensure_root_ssh() { :; }
        start_remote_screen() { :; }
        platform_pre_start
        env | grep "^HELIX_U1_RESTORE_TRIGGER=" || echo "not exported"
    '
}

@test "u1 restore trigger: only stock firmware (the --force gate) exports the trigger path" {
    export HELIX_DROPBEAR_INIT="$BATS_TEST_TMPDIR/S50dropbear"
    export -n HELIX_U1_RESTORE_TRIGGER
    local comment want
    while IFS='|' read -r comment want; do
        printf '#!/bin/sh\n%s[ x"$(custom_misc vertype 2>/dev/null)" = x"dbg" ] || exit 0\n' "$comment" > "$HELIX_DROPBEAR_INIT"
        run pre_start_exports
        [ "$status" -eq 0 ] && [[ "$output" == *"$want"* ]] || { echo "row: '$comment': $output"; return 1; }
    done <<'ROWS'
|HELIX_U1_RESTORE_TRIGGER=/home/lava/printer_data/config/helixscreen-restore-stock
# |not exported
ROWS
}

@test "u1 boot delegate: stock screen already on -> HelixScreen not started beside it" {
    chmod +x "$MOCK_ROOT/usr/bin/gui"

    run boot_delegate
    [ "$status" -eq 0 ]
    [ ! -e "$INIT_LOG" ] || fail "init called: $(cat "$INIT_LOG")"
}

@test "u1 boot delegate: busybox sh, as rcS runs it -> trigger restores, otherwise HelixScreen starts" {
    command -v busybox >/dev/null || skip "busybox not installed"
    # busybox runs its own logger applet ahead of PATH, so this case reads the
    # restore log the delegate writes itself.
    run env DELEGATE_SH="busybox sh" bash -c "$(declare -f boot_delegate); boot_delegate"
    [ "$status" -eq 0 ]
    [ "$(cat "$INIT_LOG")" = start ] || fail "init calls: $(cat "$INIT_LOG" 2>/dev/null)"

    touch "$HELIX_U1_RESTORE_TRIGGER"
    run env DELEGATE_SH="busybox sh" bash -c "$(declare -f boot_delegate); boot_delegate"
    [ "$status" -eq 0 ]
    [ -x "$MOCK_ROOT/usr/bin/gui" ] || fail "gui not re-enabled"
    grep -q STOCK "$MOCK_ROOT/etc/init.d/S99input-event-daemon" || fail "launcher not restored"
    contains "Re-enabling stock UI binary" "$(cat "$HELIX_U1_RESTORE_LOG")"
}
