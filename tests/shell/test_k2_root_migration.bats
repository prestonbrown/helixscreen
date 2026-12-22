#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Relocating a platform's payload root.
#
# A platform declares `previous_root` in assets/config/platforms.json when its
# payload belongs somewhere else. An install found there is migrated rather than
# adopted, which is the one case where INSTALL_DIR is not where the tree already
# is - so the operator's config has to be carried, the init script has to be
# repointed, and the tree left behind has to be swept.
#
# The invariant these cases exist to hold: the boot path never names a directory
# without a complete install in it. Everything is ordered around that.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
PLATFORM_SH="$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
MAIN_SH="$WORKTREE_ROOT/scripts/lib/installer/main.sh"
SERVICE_SH="$WORKTREE_ROOT/scripts/lib/installer/service.sh"

setup() {
    load helpers

    unset _HELIX_PLATFORM_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    unset INSTALL_DIR _USER_INSTALL_DIR HOST_INSTALL_ROOT STANDALONE_INSTALL
    export SUDO=""
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"

    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }

    FAKE_ROOT="$BATS_TEST_TMPDIR/root"
    mkdir -p "$FAKE_ROOT"
}

seed_install() {
    local dir="$FAKE_ROOT$1"
    mkdir -p "$dir/bin" "$dir/config"
    printf '#!/bin/sh\nexit 0\n' > "$dir/bin/helix-screen"
    chmod +x "$dir/bin/helix-screen"
    printf '{"seeded":true}\n' > "$dir/config/settings.json"
    printf '%s\n' "$dir"
}

# Point the probe at the sandbox; the real list holds absolute device paths.
use_sandbox_dirs() {
    _HELIX_KNOWN_INSTALL_DIRS=""
    for d in /opt/helixscreen /srv/helixscreen /usr/data/helixscreen \
             /user-resource/helixscreen /userdata/helixscreen \
             /mnt/UDISK/helixscreen; do
        _HELIX_KNOWN_INSTALL_DIRS="$_HELIX_KNOWN_INSTALL_DIRS $FAKE_ROOT$d"
    done
}

# Choosing to migrate

# Both trees present means a run died after extracting and before sweeping. An
# empty directory is not an install, and k1 declares no superseded root.
@test "which trees migrate to the platform's own root" {
    use_sandbox_dirs
    local platform trees want t
    while IFS='|' read -r platform trees want; do
        rm -rf "$FAKE_ROOT" && mkdir -p "$FAKE_ROOT/opt/helixscreen/bin"
        for t in $trees; do seed_install "$t" >/dev/null; done
        unset INSTALL_DIR MIGRATE_FROM_DIR

        set_install_paths "$platform"

        [ "${MIGRATE_FROM_DIR:-}" = "${want:+$FAKE_ROOT$want}" ] ||
            fail "$platform with '$trees': MIGRATE_FROM_DIR='${MIGRATE_FROM_DIR:-}'"
        [ -z "$want" ] || [ "$INSTALL_DIR" = /mnt/UDISK/helixscreen ] ||
            fail "$platform with '$trees': installs at '$INSTALL_DIR'"
    done <<'EOF'
k2|/opt/helixscreen|/opt/helixscreen
k2|/mnt/UDISK/helixscreen|
k2|/opt/helixscreen /mnt/UDISK/helixscreen|/opt/helixscreen
k2||
k1|/usr/data/helixscreen|
EOF
}

@test "an INSTALL_DIR the platform ignores does not stop the migration" {
    # k2 installs at its own root whatever INSTALL_DIR says, so the override
    # must not leave the /opt tree behind unmigrated (prestonbrown/helixscreen#1674).
    use_sandbox_dirs
    local old user_dir
    old="$(seed_install /opt/helixscreen)"
    for user_dir in "$FAKE_ROOT/somewhere/helixscreen" /mnt/UDISK/helixscreen; do
        _USER_INSTALL_DIR="$user_dir"
        INSTALL_DIR="$user_dir"

        set_install_paths k2

        [ "$INSTALL_DIR" = "/mnt/UDISK/helixscreen" ] || \
            fail "INSTALL_DIR=$user_dir landed at '$INSTALL_DIR'"
        [ "$MIGRATE_FROM_DIR" = "$old" ] || \
            fail "INSTALL_DIR=$user_dir left MIGRATE_FROM_DIR '$MIGRATE_FROM_DIR'"
    done
}

# Ordering: the boot path never names an incomplete install

_step_line() {
    grep -n "^[[:space:]]*$1\b" "$MAIN_SH" | head -1 | cut -d: -f1
}

@test "main.sh moves state, extracts, installs the service and sweeps in that order" {
    local step line last=0
    for step in migrate_previous_state_dir extract_release install_service start_service cleanup_migrated_install; do
        line=$(_step_line "$step")
        [ -n "$line" ] && [ "$line" -gt "$last" ] || fail "$step is missing or out of order (line '$line')"
        last=$line
    done
}

# The self-update escape hatch

# The script is edited in place, never replaced, so platform customizations
# survive (#314).
@test "a self-update repoints DAEMON_DIR only when migrating" {
    . "$SERVICE_SH"
    local init="$BATS_TEST_TMPDIR/S99helixscreen" from want
    HELIX_SELF_UPDATE=1
    INIT_SCRIPT_DEST="$init"
    INSTALL_DIR="/mnt/UDISK/helixscreen"
    while IFS='|' read -r from want; do
        printf 'DAEMON_DIR="/opt/helixscreen"\n# LOCAL CUSTOMIZATION\n' > "$init"
        MIGRATE_FROM_DIR="$from"

        run install_service_sysv
        [ "$status" -eq 0 ] && grep -qx "DAEMON_DIR=\"$want\"" "$init" && grep -q 'LOCAL CUSTOMIZATION' "$init" ||
            fail "migrating from '$from': $(cat "$init")"
    done <<'EOF'
/opt/helixscreen|/mnt/UDISK/helixscreen
|/opt/helixscreen
EOF
}

# Carrying the operator's files off the old tree

_load_release() {
    export GITHUB_REPO="prestonbrown/helixscreen"
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    mkdir -p "$TMP_DIR"
}

@test "config is read from the tree being migrated away from" {
    _load_release
    local old="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$old/config"
    printf '{"moonraker_host":"kept"}\n' > "$old/config/settings.json"
    printf 'HELIX_LOG_LEVEL=debug\n' > "$old/config/helixscreen.env"

    backup_existing_config "$old"

    [ -n "$BACKUP_CONFIG" ] || fail "no config was backed up"
    grep -q 'kept' "$BACKUP_CONFIG" || fail "the operator's settings were not carried"
    grep -q 'HELIX_LOG_LEVEL=debug' "$BACKUP_ENV" || fail "helixscreen.env was not carried"
}

@test "the config source is the migrating tree, else the install root" {
    _load_release
    INSTALL_DIR="$BATS_TEST_TMPDIR/mnt/UDISK/helixscreen"
    local old="$BATS_TEST_TMPDIR/opt/helixscreen" from want
    mkdir -p "$old" "$INSTALL_DIR"
    for from in "$old" ""; do
        MIGRATE_FROM_DIR="$from"
        want="${from:-$INSTALL_DIR}"
        run _config_source_dir
        [ "$output" = "$want" ] || fail "migrating from '$from': read config from '$output'"
    done
}

# Clearing the payload's directory of state

@test "state moves out whole and never clobbers; a payload is not state" {
    _load_release
    PREVIOUS_STATE_DIR="$BATS_TEST_TMPDIR/mnt/UDISK/helixscreen"
    STATE_DIR="$BATS_TEST_TMPDIR/mnt/UDISK/helixscreen-state"
    INSTALL_DIR="$PREVIOUS_STATE_DIR"
    mkdir -p "$PREVIOUS_STATE_DIR/cache" "$PREVIOUS_STATE_DIR/something_else" "$STATE_DIR/cache"
    echo older > "$PREVIOUS_STATE_DIR/cache/marker"
    echo newer > "$STATE_DIR/cache/marker"

    migrate_previous_state_dir

    grep -q newer "$STATE_DIR/cache/marker"          || fail "clobbered the newer copy"
    grep -q older "$STATE_DIR/cache.previous/marker" || fail "lost the older copy"
    [ -d "$STATE_DIR/something_else" ]               || fail "an unnamed subdir was left behind"
    [ -z "$(ls -A "$PREVIOUS_STATE_DIR")" ] ||
        fail "the payload's directory still holds: $(ls -A "$PREVIOUS_STATE_DIR")"

    mkdir -p "$PREVIOUS_STATE_DIR/bin" "$PREVIOUS_STATE_DIR/assets"
    printf '#!/bin/sh\n' > "$PREVIOUS_STATE_DIR/bin/helix-screen"
    chmod +x "$PREVIOUS_STATE_DIR/bin/helix-screen"

    migrate_previous_state_dir

    [ -d "$PREVIOUS_STATE_DIR/assets" ] || fail "folded an install into the state root"
}

# Sweeping the tree left behind

_stage_sweep() {
    _load_release
    MIGRATE_FROM_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    INSTALL_DIR="$BATS_TEST_TMPDIR/mnt/UDISK/helixscreen"
    mkdir -p "$MIGRATE_FROM_DIR" "$INSTALL_DIR/bin" "$INSTALL_DIR/config"
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    printf '{}\n' > "$INSTALL_DIR/config/settings.json"
}

# The tree left behind is the only working install, or the only copy of the
# operator's config, until the new root holds both.
@test "the old tree goes only once the new one has a binary and a config" {
    local missing want
    while IFS='|' read -r missing want; do
        rm -rf "$BATS_TEST_TMPDIR/opt" "$BATS_TEST_TMPDIR/mnt"
        _stage_sweep
        [ -z "$missing" ] || rm "$INSTALL_DIR/$missing"
        cleanup_migrated_install
        [ -d "$MIGRATE_FROM_DIR" ] && got=stays || got=goes
        [ "$got" = "$want" ] || fail "new root missing '$missing': old tree $got"
    done <<'EOF'
|goes
bin/helix-screen|stays
config/settings.json|stays
EOF
}

@test "a path that is not an install root is refused" {
    _stage_sweep
    MIGRATE_FROM_DIR="$BATS_TEST_TMPDIR/mnt/UDISK"
    mkdir -p "$MIGRATE_FROM_DIR/printer_data"
    run cleanup_migrated_install
    [ -d "$MIGRATE_FROM_DIR/printer_data" ] || fail "removed a mount root"
    echo "$output" | grep -qi 'refus' || fail "swept a bare mount root silently"
}

# Moonraker's frozen path:

_load_moonraker() {
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"
    host_refuse_mod_owned() { :; }
}

_conf_with_path() {
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    cat > "$conf" <<CONF
[server]
host: 0.0.0.0

[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: $1

[update_manager klipper]
type: git_repo
path: ~/klipper
CONF
    printf '%s\n' "$conf"
}

@test "the update_manager path: follows the install root, in our section only" {
    _load_moonraker
    INSTALL_DIR="/mnt/UDISK/helixscreen"
    local conf before

    conf=$(_conf_with_path /opt/helixscreen)
    sync_update_manager_path "$conf"
    grep -q '^path: /mnt/UDISK/helixscreen$' "$conf" || fail "path: was not repointed: $(grep '^path:' "$conf")"
    grep -q '^path: ~/klipper$' "$conf" || fail "rewrote somebody else's section"

    rm -f "${conf}.bak.helixscreen"
    before=$(cat "$conf")
    sync_update_manager_path "$conf"
    [ "$(cat "$conf")" = "$before" ] || fail "rewrote a conf that was already correct"
    [ ! -f "${conf}.bak.helixscreen" ] || fail "took a backup for a no-op"
}
