#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# helixconfig.json.backup is the pre-settings.json rolling backup, superseded but
# still read as the lowest-priority entry in Config::init's restore chain. Uninstall
# took it along with the whole state dir; install never swept it, so it sat on the
# smallest partition on the box forever. Retiring it is only safe once the current
# backup exists beside it -- otherwise it is the last copy of the user's settings.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    export SUDO=""
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"

    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }

    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var-lib"
    export HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root-home"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/klipper"
    mkdir -p "$HELIX_STATE_VAR_LIB" "$HELIX_STATE_ROOT_HOME" "$KLIPPER_HOME/.helixscreen"
}

seed() {  # <dir> <files...>
    local dir=$1; shift
    mkdir -p "$dir"
    local f; for f in "$@"; do echo "{}" > "$dir/$f"; done
}

# Each tier is judged on its own: a legacy backup goes only where the current one
# sits beside it, else it is the last copy.
@test "retire_legacy_config_backups drops a legacy backup only beside a current one, in every tier" {
    seed "$HELIX_STATE_VAR_LIB" helixconfig.json.backup settings.json.backup helixscreen.env.backup
    seed "$HELIX_STATE_ROOT_HOME" helixconfig.json.backup
    seed "$KLIPPER_HOME/.helixscreen" helixconfig.json.backup settings.json.backup
    run retire_legacy_config_backups
    [ "$status" -eq 0 ]
    [ ! -f "$HELIX_STATE_VAR_LIB/helixconfig.json.backup" ]
    [ ! -f "$KLIPPER_HOME/.helixscreen/helixconfig.json.backup" ]
    [ -f "$HELIX_STATE_ROOT_HOME/helixconfig.json.backup" ]
    [ -f "$HELIX_STATE_VAR_LIB/settings.json.backup" ]
    [ -f "$HELIX_STATE_VAR_LIB/helixscreen.env.backup" ]
}
