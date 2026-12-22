#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The installer now keeps a copy of the disabled-services ledger in more than
# one place, so reenable_disabled_services() and error_handler() must look
# past ${INSTALL_DIR}/config for a surviving copy after an interrupted
# install or --clean (prestonbrown/helixscreen#1618).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"

    export KLIPPER_CONFIG_DIR="$BATS_TEST_TMPDIR/printer_data/config"
    mkdir -p "$KLIPPER_CONFIG_DIR"

    unset _HELIX_COMMON_SOURCED
    unset _HELIX_COMPETING_UIS_SOURCED
    unset _HELIX_UNINSTALL_SOURCED

    kill_process_by_name() { :; }
    export -f kill_process_by_name
    detect_init_system() { INIT_SYSTEM="systemd"; }
    export -f detect_init_system
    INIT_SYSTEM="systemd"
    AD5M_FIRMWARE=""
    PREVIOUS_UI_SCRIPT=""
    SERVICE_NAME="helixscreen"
    HELIX_INIT_SCRIPTS=""
    HELIX_INSTALL_DIRS="$INSTALL_DIR"
    HELIX_PROCESSES=""
    SUDO=""
    GITHUB_REPO="prestonbrown/helixscreen"
    CLEANUP_TMP=false
    BACKUP_CONFIG=""
    BACKUP_ENV=""

    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"

    # Override the no-op logging from helpers.bash so message text is
    # assertable (bats runs each test in its own subshell, so this is
    # test-scoped and never leaks into another file).
    log_info() { printf '%s\n' "$*"; }
    log_warn() { printf '%s\n' "$*"; }
    log_error() { printf '%s\n' "$*"; }
    log_success() { printf '%s\n' "$*"; }
}

# error_handler() reads $? as the exit code to report, so give it one before
# calling.
_trigger_error_handler() {
    (exit 3)
    error_handler 42
}

# --- Interrupted state A: --clean stranded the ledger at .clean-keep ---

# $PD is printer_data/config, $IN the install dir, $RB a rollback mount.
@test "reenable_disabled_services finds a ledger wherever a run can strand it" {
    local ui="$BATS_TEST_TMPDIR/S99start_app" PD="$KLIPPER_CONFIG_DIR" IN="$INSTALL_DIR"
    local RB="$BATS_TEST_TMPDIR/mnt/UDISK" name at also want got
    while IFS='|' read -r name at also want; do
        rm -rf "$PD/.disabled_services.clean-keep" "$IN".old* "$RB"
        touch "$ui"; chmod -x "$ui"
        eval "at=$at also=$also"
        mkdir -p "$(dirname "$at")"
        [ -z "$also" ] || mkdir -p "$also"
        echo "sysv-chmod:$ui" > "$at"
        HELIX_ROLLBACK_CANDIDATES="$RB"
        reenable_disabled_services >/dev/null
        got=0; [ ! -x "$ui" ] || got=1
        [ "$HELIX_DISABLED_RECORD_FOUND$got" = "$want$want" ] || { echo "row: $name: found=$HELIX_DISABLED_RECORD_FOUND x=$got"; return 1; }
    done <<'ROWS'
interrupted --clean|$PD/.disabled_services.clean-keep||1
interrupted first-install swap|$IN.old/config/.disabled_services||1
timestamped backup|$IN.old.1700000000/config/.disabled_services||1
older backup a newer one lacks|$IN.old.1700000000/config/.disabled_services|$IN.old.1800000000/config|1
rollback mount|$RB/helixscreen-rollback/helixscreen/config/.disabled_services||1
tree moved aside|$RB/helixscreen-rollback.kept.1/config/.disabled_services||1
kept suffix not a number|$RB/helixscreen-rollback.kept.old/config/.disabled_services||0
ROWS
}

# --- Interrupted state B: an interrupted first-install swap stranded the
# --- ledger at ${INSTALL_DIR}.old ---

# --- Other backup forms release.sh's extract_release can leave INSTALL_BACKUP
# --- pointing at, which this module derives independently of that variable
# --- (see _disabled_services_ledger_candidates) ---

@test "reenable_disabled_services takes the newer of two ledgers" {
    local new="$BATS_TEST_TMPDIR/S_new" old="$BATS_TEST_TMPDIR/S_old"
    local PD="$KLIPPER_CONFIG_DIR" IN="$INSTALL_DIR" RB="$BATS_TEST_TMPDIR/mnt/UDISK"
    local name win lose backup
    while IFS='|' read -r name win lose backup; do
        rm -rf "$PD/.disabled_services.clean-keep" "$PD/helixscreen" "$IN".old* "$IN/config/.disabled_services" "$RB"
        touch "$new" "$old"; chmod -x "$new" "$old"
        eval "win=$win lose=$lose backup=$backup"
        mkdir -p "$(dirname "$win")" "$(dirname "$lose")"
        echo "sysv-chmod:$new" > "$win"
        echo "sysv-chmod:$old" > "$lose"
        HELIX_ROLLBACK_CANDIDATES="$RB" INSTALL_BACKUP="$backup"
        reenable_disabled_services >/dev/null
        [ -x "$new" ] && [ ! -x "$old" ] || { echo "row: $name"; return 1; }
    done <<'ROWS'
newest timestamped backup|$IN.old.1800000000/config/.disabled_services|$IN.old.1700000000/config/.disabled_services|
unset clock counts as older|$IN.old.1700000000/config/.disabled_services|$IN.old.99999/config/.disabled_services|
tree moved aside last|$RB/helixscreen-rollback.kept.10/config/.disabled_services|$RB/helixscreen-rollback.kept.9/config/.disabled_services|
this run's backup|$RB/helixscreen-rollback/helixscreen/config/.disabled_services|$IN.old/config/.disabled_services|$RB/helixscreen-rollback/helixscreen
live ledger over clean-keep|$IN/config/.disabled_services|$PD/.disabled_services.clean-keep|
printer_data over clean-keep|$PD/helixscreen/.disabled_services|$PD/.disabled_services.clean-keep|
ROWS
}

# --- Precedence: a live ledger must win over a stranded one ---

# --- error_handler: must not claim original state when it did not restore ---

@test "error_handler copies a stranded ledger forward and still claims the original state" {
    local IN="$INSTALL_DIR" RB="$BATS_TEST_TMPDIR/mnt/UDISK" name at backup
    while IFS='|' read -r name at backup; do
        echo "row: $name"
        rm -rf "$IN".old* "$IN/config/.disabled_services" "$RB"
        eval "at=$at backup=$backup"
        if [ -n "$at" ]; then
            mkdir -p "$(dirname "$at")"
            echo "sysv-chmod:/etc/init.d/S99start_app" > "$at"
        fi
        HELIX_ROLLBACK_CANDIDATES="$RB" INSTALL_BACKUP="$backup"
        run _trigger_error_handler
        contains "Your system should be in its original state." "$output"
        lacks "could not be recorded for recovery" "$output"
        [ -z "$at" ] || grep -q S99start_app "$IN/config/.disabled_services" || { echo "row: $name: not copied"; return 1; }
    done <<'ROWS'
nothing stranded||
stranded in .old|$IN.old/config/.disabled_services|
timestamped backup|$IN.old.1700000000/config/.disabled_services|$IN.old.1700000000
rollback mount|$RB/helixscreen-rollback/helixscreen/config/.disabled_services|$RB/helixscreen-rollback/helixscreen
ROWS
}

@test "error_handler: a ledger it cannot copy forward drops the original-state claim" {
    mkdir -p "${INSTALL_DIR}.old/config"
    echo "sysv-chmod:/etc/init.d/S99start_app" > "${INSTALL_DIR}.old/config/.disabled_services"

    # Force the restore copy to fail without depending on real filesystem
    # permissions (this suite may run as root, which ignores them).
    cp() { return 1; }

    run _trigger_error_handler

    [ ! -f "${INSTALL_DIR}/config/.disabled_services" ] || fail "ledger should not have been copied forward"
    contains "could not be recorded for recovery" "$output"
    lacks "Your system should be in its original state." "$output"
}
