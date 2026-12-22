#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for service management (service.sh)
# Covers install/stop/hooks/ownership for services.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Source modules (reset source guards so each test gets a fresh load)
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_SERVICE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"

    # Set required globals
    export INIT_SYSTEM="systemd"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
    export SERVICE_NAME="helixscreen"
    export SUDO=""
    export KLIPPER_USER=""
    export KLIPPER_HOME=""
    export HELIX_INIT_SCRIPTS=""
    export HELIX_PROCESSES="helix-screen helix-splash helix-watchdog"
    export PLATFORM=""

    # Create fake /etc/systemd/system in tmpdir for systemd tests
    export FAKE_SYSTEMD_DIR="$BATS_TEST_TMPDIR/etc/systemd/system"
    mkdir -p "$FAKE_SYSTEMD_DIR"

    mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/bin"
    mkdir -p "$(dirname "$INIT_SCRIPT_DEST")"
}

# Helper: create a SUDO wrapper that rewrites /etc/systemd/system/ paths to tmpdir
# This avoids mocking cp/sed (which causes infinite recursion)
setup_sudo_redirect() {
    local wrapper="$BATS_TEST_TMPDIR/bin/sudo_redirect"
    mkdir -p "$(dirname "$wrapper")"
    cat > "$wrapper" << 'SUDOEOF'
#!/bin/sh
# Rewrite /etc/systemd/system/ paths to test tmpdir
new_args=""
for arg in "$@"; do
    case "$arg" in
        /etc/systemd/system/*)
            basename="${arg##*/}"
            arg="${FAKE_SYSTEMD_DIR}/${basename}"
            ;;
    esac
    new_args="$new_args \"$arg\""
done
eval $new_args
SUDOEOF
    chmod +x "$wrapper"
    SUDO="$wrapper"
}

# Helper: create a systemd service template in the install config dir
create_service_template() {
    cat > "$INSTALL_DIR/config/helixscreen.service" << 'EOF'
[Unit]
Description=HelixScreen UI
After=network.target

[Service]
User=@@HELIX_USER@@
Group=@@HELIX_GROUP@@
WorkingDirectory=@@INSTALL_DIR@@
ExecStart=@@INSTALL_DIR@@/bin/helix-screen

[Install]
WantedBy=multi-user.target
EOF
}

# Helper: create a SysV init template in the install config dir
create_init_template() {
    cat > "$INSTALL_DIR/config/helixscreen.init" << 'INITEOF'
#!/bin/sh
DAEMON_DIR="/opt/helixscreen"
case "$1" in
    start) "$DAEMON_DIR/bin/helix-screen" & ;;
    stop)  killall helix-screen 2>/dev/null ;;
    status) pidof helix-screen >/dev/null ;;
    *) echo "Usage: $0 {start|stop|status}" ;;
esac
INITEOF
    chmod +x "$INSTALL_DIR/config/helixscreen.init"
}

# install_service_systemd

@test "install_service_systemd stops on a missing template or a failed daemon-reload" {
    run install_service_systemd
    [ "$status" -ne 0 ]
    create_service_template
    setup_sudo_redirect
    mock_command_fail "systemctl"
    run install_service_systemd
    [ "$status" -ne 0 ]
}

@test "install_service_systemd: replaces @@HELIX_USER@@ and @@INSTALL_DIR@@" {
    create_service_template
    mock_command_script "systemctl" 'exit 0'
    setup_sudo_redirect
    KLIPPER_USER="biqu"

    install_service_systemd

    local dest="$FAKE_SYSTEMD_DIR/helixscreen.service"
    [ -f "$dest" ]
    grep -q "User=biqu" "$dest"
    grep -q "Group=biqu" "$dest"
    grep -q "ExecStart=$INSTALL_DIR/bin/helix-screen" "$dest"
}

@test "install_update_watcher_systemd: installed units carry no @@ placeholder" {
    cp "$WORKTREE_ROOT/config/helixscreen-update.service" \
       "$WORKTREE_ROOT/config/helixscreen-update.path" "$INSTALL_DIR/config/"
    mock_command_script "systemctl" 'exit 0'
    setup_sudo_redirect

    install_update_watcher_systemd

    local svc="$FAKE_SYSTEMD_DIR/helixscreen-update.service"
    [ -f "$svc" ]
    [ -f "$FAKE_SYSTEMD_DIR/helixscreen-update.path" ]
    run grep -nE '@@[A-Z_]+@@' "$svc" "$FAKE_SYSTEMD_DIR/helixscreen-update.path"
    [ "$status" -eq 1 ]
    grep -qF "$(dirname "$INSTALL_DIR")/.helixscreen/self_restart_sentinel" "$svc"
}

# install_service_sysv

@test "install_service_sysv: missing init template exits with error" {
    rm -f "$INSTALL_DIR/config/helixscreen.init"

    run install_service_sysv
    [ "$status" -ne 0 ]
}

@test "install_service_sysv: DAEMON_DIR is updated to INSTALL_DIR" {
    create_init_template

    install_service_sysv

    grep -q "DAEMON_DIR=\"$INSTALL_DIR\"" "$INIT_SCRIPT_DEST"
}

# Z-Mod links the init.d name into its own tree and re-creates the link at every
# boot, so the boot path runs the link target.
@test "install_service_sysv keeps an init link into a mod tree and points its target at INSTALL_DIR" {
    create_init_template
    local target="$BATS_TEST_TMPDIR/zmod/.shell/root/S80helixscreen" link
    mkdir -p "$(dirname "$target")"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    for link in "$target" ../../zmod/.shell/root/S80helixscreen; do
        echo "row: $link"
        printf '#!/bin/sh\nDAEMON_DIR="/srv/helixscreen"\n' > "$target"
        ln -sfn "$link" "$INIT_SCRIPT_DEST"
        install_service_sysv
        [ "$(readlink "$INIT_SCRIPT_DEST")" = "$link" ] || { echo "row: $link: link replaced"; return 1; }
        grep -q "DAEMON_DIR=\"$INSTALL_DIR\"" "$target" || { echo "row: $link: target not rewritten"; return 1; }
        [ -x "$target" ]
    done
}

@test "install_service_sysv: an init that hands off to the install's own script is left alone" {
    # Z-Mod's S80helixscreen execs the install's config/helixscreen.init
    # (ghzserg/zmod#824); the file is Z-Mod's, reached through its boot-time link.
    create_init_template
    local target="$BATS_TEST_TMPDIR/zmod/.shell/root/S80helixscreen"
    mkdir -p "$(dirname "$target")"
    printf '#!/bin/sh\nINIT=%s/config/helixscreen.init\n[ -f "$INIT" ] || exit 0\nexec sh "$INIT" "$@"\n' \
        "$INSTALL_DIR" > "$target"
    local before
    before=$(cat "$target")
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    mkdir -p "$(dirname "$INIT_SCRIPT_DEST")"
    ln -s "$target" "$INIT_SCRIPT_DEST"

    install_service_sysv

    [ -L "$INIT_SCRIPT_DEST" ]
    [ "$(cat "$target")" = "$before" ]
}

@test "install_service_sysv: a hand-off to another install's script is replaced" {
    create_init_template
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    mkdir -p "$(dirname "$INIT_SCRIPT_DEST")"
    printf '#!/bin/sh\nexec sh /elsewhere/config/helixscreen.init "$@"\n' > "$INIT_SCRIPT_DEST"

    install_service_sysv

    grep -q "DAEMON_DIR=\"$INSTALL_DIR\"" "$INIT_SCRIPT_DEST"
}

# Self-update: stale PLATFORM_HOOKS path migration

# Helper: seed an already-installed init script at INIT_SCRIPT_DEST with
# the pre-2026-04-20 buggy PLATFORM_HOOKS path (wrong 'assets/config/' prefix).
seed_installed_buggy_init() {
    cat > "$INIT_SCRIPT_DEST" << 'BUGEOF'
#!/bin/sh
DAEMON_DIR="/opt/helixscreen"
PLATFORM_HOOKS="${DAEMON_DIR}/assets/config/platform/hooks.sh"
if [ -f "$PLATFORM_HOOKS" ]; then
    . "$PLATFORM_HOOKS"
fi
# platform-specific customization that must survive migration
platform_pre_start() { echo "zmod-custom" > /tmp/marker; }
BUGEOF
    chmod +x "$INIT_SCRIPT_DEST"
}

# A self-update edits the installed init script and never copies the tarball's
# over it (#314).
@test "install_service_sysv: self-update moves the stale hooks path and keeps the user's edits" {
    create_init_template
    seed_installed_buggy_init
    HELIX_SELF_UPDATE=1
    install_service_sysv
    refute_grep 'assets/config/platform/hooks\.sh' "$INIT_SCRIPT_DEST"
    grep -q 'PLATFORM_HOOKS="\${DAEMON_DIR}/platform/hooks.sh"' "$INIT_SCRIPT_DEST"
    grep -q 'zmod-custom' "$INIT_SCRIPT_DEST"
    refute_grep 'Usage: \$0' "$INIT_SCRIPT_DEST"
    [ -x "$INIT_SCRIPT_DEST" ]
}

@test "install_service_sysv: self-update adds the add-on tool directories to a bare PATH line" {
    local target="$BATS_TEST_TMPDIR/mod/S80helixscreen"
    mkdir -p "$(dirname "$target")"
    seed_bare_path_init
    mv "$INIT_SCRIPT_DEST" "$target"
    ln -s "$target" "$INIT_SCRIPT_DEST"
    HELIX_SELF_UPDATE=1
    install_service_sysv
    [ "$(readlink "$INIT_SCRIPT_DEST")" = "$target" ]
    grep -qxF 'export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}:/usr/local/bin:/opt/bin:/opt/sbin"' "$target"
    grep -q 'zmod-custom' "$target"
    [ "$(stat -c %a "$target")" = 755 ]
    [ "$(ls -A "$(dirname "$target")")" = S80helixscreen ]
}

@test "install_service_sysv: self-update leaves a customized PATH line alone" {
    cat > "$INIT_SCRIPT_DEST" << 'PATHEOF'
#!/bin/sh
export PATH="/usr/sbin:/usr/bin:/sbin:/bin:/custom/bin:${PATH:-}"
PATHEOF
    local before
    before=$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')
    HELIX_SELF_UPDATE=1

    install_service_sysv

    [ "$before" = "$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')" ]
}

# A sed that behaves like BusyBox sed before 1.37 on a full filesystem: under
# -i it leaves an empty file at the name it was given and exits 0.
fake_sed_that_empties_on_write() {
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    cat > "$BATS_TEST_TMPDIR/fakebin/sed" << 'SEDEOF'
#!/bin/sh
for last; do :; done
: > "$last"
exit 0
SEDEOF
    chmod +x "$BATS_TEST_TMPDIR/fakebin/sed"
    PATH="$BATS_TEST_TMPDIR/fakebin:$PATH"
}

seed_bare_path_init() {
    cat > "$INIT_SCRIPT_DEST" << 'PATHEOF'
#!/bin/sh
export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}"
platform_pre_start() { echo "zmod-custom" > /tmp/marker; }
PATHEOF
    chmod 755 "$INIT_SCRIPT_DEST"
}

@test "install_service_sysv: a sed that writes nothing on a full disk leaves the init script byte-identical" {
    seed_bare_path_init
    local before
    before=$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')
    fake_sed_that_empties_on_write
    HELIX_SELF_UPDATE=1

    install_service_sysv

    [ "$before" = "$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')" ]
    [ -x "$INIT_SCRIPT_DEST" ]
    [ -z "$(ls -A "$(dirname "$INIT_SCRIPT_DEST")" | grep -v '^S99helixscreen$')" ]
}

@test "_sed_inplace: a temp copy that cannot be created leaves the file untouched" {
    seed_bare_path_init
    local before
    before=$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    printf '#!/bin/sh\necho "cp: No space left on device" >&2\nexit 1\n' > "$BATS_TEST_TMPDIR/fakebin/cp"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/cp"
    PATH="$BATS_TEST_TMPDIR/fakebin:$PATH"

    run _sed_inplace 's|bin|BIN|' "$INIT_SCRIPT_DEST"

    [ "$status" -ne 0 ]
    [ "$before" = "$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')" ]
    [ -z "$(ls -A "$(dirname "$INIT_SCRIPT_DEST")" | grep -v '^S99helixscreen$')" ]
}

# install_service (dispatcher)

@test "install_service follows INIT_SYSTEM" {
    create_service_template
    create_init_template
    mock_command_script "systemctl" 'exit 0'
    setup_sudo_redirect
    INIT_SYSTEM="systemd"
    install_service "pi"
    [ -f "$FAKE_SYSTEMD_DIR/helixscreen.service" ]
    [ ! -e "$INIT_SCRIPT_DEST" ]
    INIT_SYSTEM="sysv"
    install_service "ad5m"
    [ -x "$INIT_SCRIPT_DEST" ]
}

# install_service: mod-managed host
#
# The mod does not start the payload, so the installer installs its own
# service. set_install_paths points INIT_SCRIPT_DEST at the mod chroot's
# /etc/init.d; install_service must take the ordinary SysV path and land the
# script there, creating the directory, which a stock rig does not have.

# The mod's start.sh runs what is in the chroot's init.d, so creating the absent
# directory is half the install.
@test "install_service: a mod-managed host gets its init script in the chroot and no systemd unit" {
    HOST_SERVICE_MECHANISM="mod-managed"
    INIT_SYSTEM="sysv"
    create_init_template
    create_service_template
    setup_sudo_redirect
    HOST_MOD_CHROOT="$BATS_TEST_TMPDIR/usr/data/.mod/.forge-x"
    mkdir -p "$HOST_MOD_CHROOT/etc"
    INIT_SCRIPT_DEST="$HOST_MOD_CHROOT/etc/init.d/S80helixscreen"
    run install_service "ad5x"
    [ "$status" -eq 0 ]
    [ -x "$INIT_SCRIPT_DEST" ]
    [ ! -f "$FAKE_SYSTEMD_DIR/helixscreen.service" ]
}

# stop_service

# A self-update leaves the restart to the watchdog, so it stops nothing.
@test "stop_service stops the running service, except during a self-update" {
    local log="$BATS_TEST_TMPDIR/stopped" alt="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    local name init self script rc want
    mock_command "killall" ""
    mock_command_script "pidof" 'exit 1'
    mock_command_script "systemctl" "case \"\$*\" in *is-active*) exit 0 ;; *stop*) echo stop >> '$log'; [ ! -e '$log.fail' ]; exit ;; esac; exit 0"
    while IFS='|' read -r name init self script rc want; do
        rm -f "$log" "$log.fail" "$INIT_SCRIPT_DEST" "$alt"
        INIT_SYSTEM="$init" HELIX_SELF_UPDATE="$self" HELIX_INIT_SCRIPTS=""
        export HELIX_SELF_UPDATE
        [ "$rc" = 0 ] || touch "$log.fail"
        if [ -n "$script" ]; then
            [ "$script" != alt ] || HELIX_INIT_SCRIPTS="$alt"
            script=$([ "$script" = alt ] && echo "$alt" || echo "$INIT_SCRIPT_DEST")
            printf '#!/bin/sh\n[ "$1" = stop ] && echo stop >> "%s"\n' "$log" > "$script"
            chmod +x "$script"
        fi
        run stop_service
        [ "$status" -eq 0 ] || { echo "row: $name: exit $status"; return 1; }
        [ "$([ -e "$log" ] && echo stopped || echo left)" = "$want" ] || { echo "row: $name: want $want"; return 1; }
    done <<'ROWS'
systemd|systemd|||0|stopped
systemd, stop fails|systemd|||1|stopped
systemd self-update|systemd|1||0|left
sysv|sysv||dest|0|stopped
sysv, another init script|sysv||alt|0|stopped
sysv self-update|sysv|1|dest|0|left
ROWS
}

# deploy_platform_hooks

# Release tarballs ship hooks under assets/config/platform/, never config/platform/.
@test "deploy_platform_hooks takes the hooks from assets/config/platform, and none is fine" {
    local decoy="$INSTALL_DIR/config/platform/hooks-k2.sh" src="$INSTALL_DIR/assets/config/platform/hooks-k2.sh"
    mkdir -p "$(dirname "$decoy")" "$(dirname "$src")"
    echo 'exit 42' > "$decoy"
    run deploy_platform_hooks "$INSTALL_DIR" "k2"
    [ "$status" -eq 0 ]
    [ ! -f "$INSTALL_DIR/platform/hooks.sh" ]
    echo 'platform_stop_competing_uis() { :; }' > "$src"
    deploy_platform_hooks "$INSTALL_DIR" "k2"
    [ -x "$INSTALL_DIR/platform/hooks.sh" ]
    cmp "$src" "$INSTALL_DIR/platform/hooks.sh"
}

# fix_install_ownership

# -h keeps chown on a symlink itself: config symlinks point outside INSTALL_DIR.
# A tarball extracted by root carries the builder's numeric uid, so root is
# normalized too.
@test "fix_install_ownership gives the tree to the service user, following no symlinks" {
    local log="$BATS_TEST_TMPDIR/chown_log" name user dir want
    mock_command_script "chown" 'echo "$@" >> "'"$log"'"'
    while IFS='|' read -r name user dir want; do
        rm -f "$log"
        KLIPPER_USER="$user" INSTALL_DIR="$BATS_TEST_TMPDIR/$dir"
        fix_install_ownership
        if [ -z "$want" ]; then
            [ ! -e "$log" ] || { echo "row: $name: chowned: $(cat "$log")"; return 1; }
        else
            grep -q -- "-Rh $want $INSTALL_DIR" "$log" || { echo "row: $name: $(cat "$log" 2>&1)"; return 1; }
        fi
    done <<'ROWS'
service user|biqu|opt/helixscreen|biqu:biqu
root|root|opt/helixscreen|root:root
no user||opt/helixscreen|
no install dir|root|not/here|
ROWS
}

# A refused chown must not end the installer under set -eu; NoNewPrivileges
# refuses both.
@test "fix_install_ownership falls back to sudo and survives both refusing" {
    KLIPPER_USER="biqu"
    local log="$BATS_TEST_TMPDIR/sudo_log"
    mock_command_fail "chown"
    mock_command_script "sudo" 'echo "$@" >> "'"$log"'"'
    SUDO="$BATS_TEST_TMPDIR/bin/sudo"
    run fix_install_ownership
    [ "$status" -eq 0 ]
    grep -q "chown" "$log"
    mock_command_fail "sudo"
    run fix_install_ownership
    [ "$status" -eq 0 ]
}

# fix_user_config_ownership

# printer_data/config/helixscreen with the contents a root-run install leaves.
# The payload ships the rule script in config/.
install_owner_script() {
    cp "$WORKTREE_ROOT/config/fix-user-config-owner.sh" "$INSTALL_DIR/config/"
}

# Sets KLIPPER_HOME and USER_CONFIG_DIR.
stage_user_config_dir() {
    install_owner_script
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/qidi"
    USER_CONFIG_DIR="$KLIPPER_HOME/printer_data/config/helixscreen"
    local dir="$USER_CONFIG_DIR"
    mkdir -p "$dir/themes" "$dir/custom_images" "$dir/printer_database.d"
    : > "$dir/settings.json"
    : > "$dir/crash_history.json"
}

@test "fix_user_config_ownership: gives the printer_data helixscreen tree to the service user" {
    KLIPPER_USER="nobody"
    KLIPPER_GROUP="users"
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    stage_user_config_dir
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    fix_user_config_ownership

    [ "$(cat "$chown_log")" = "-Rh nobody:users $USER_CONFIG_DIR" ]
}

@test "fix_user_config_ownership: repairs a root-owned tree through sudo when bare chown is refused" {
    KLIPPER_USER="nobody"
    local sudo_log="$BATS_TEST_TMPDIR/sudo_log"
    stage_user_config_dir
    mock_command_script "chown" 'exit 1'
    SUDO="$BATS_TEST_TMPDIR/bin/fake_sudo"
    mock_command_script "fake_sudo" 'echo "$@" >> "'"$sudo_log"'"'

    fix_user_config_ownership

    [ "$(cat "$sudo_log")" = "sh $INSTALL_DIR/config/fix-user-config-owner.sh nobody nobody $USER_CONFIG_DIR" ]
}

@test "fix_user_config_ownership: survives when both chown and sudo fail" {
    KLIPPER_USER="nobody"
    stage_user_config_dir
    mock_command_script "chown" 'exit 1'
    SUDO="false"

    run fix_user_config_ownership
    [ "$status" -eq 0 ]
}

# On the U1 printer_data belongs to lava while the service runs as root, so a
# root service must not take the tree back.
@test "fix_user_config_ownership leaves alone a tree that is not the service user's to take" {
    local log="$BATS_TEST_TMPDIR/chown_log" name user home tree
    mock_command_script "chown" 'echo "$@" >> "'"$log"'"'
    while IFS='|' read -r name user home tree; do
        rm -rf "$BATS_TEST_TMPDIR/home"
        unset KLIPPER_CONFIG_DIR
        stage_user_config_dir
        KLIPPER_USER="$user" KLIPPER_GROUP="$user"
        [ "$tree" = yes ] || rm -rf "$USER_CONFIG_DIR"
        [ "$home" = yes ] || KLIPPER_HOME=""
        run fix_user_config_ownership
        [ "$status" -eq 0 ] && [ ! -e "$log" ] || { echo "row: $name"; return 1; }
    done <<'ROWS'
no user||yes|yes
root service user|root|yes|yes
no config directory|nobody|yes|no
no known Klipper dir|nobody|no|no
ROWS
}

# fix-user-config-owner.sh and its start-time caller

# Real find against files this test user owns, so "nobody" is the wrong owner
# and the current user is the right one. chown is always the mock.
stage_owner_script_tree() {
    OWNER_SCRIPT="$WORKTREE_ROOT/config/fix-user-config-owner.sh"
    OWNER_TREE="$BATS_TEST_TMPDIR/owner_tree/helixscreen"
    CHOWN_LOG="$BATS_TEST_TMPDIR/chown_log"
    mkdir -p "$OWNER_TREE/themes"
    : > "$OWNER_TREE/settings.json"
    mock_command_script "chown" 'echo "$@" >> "'"$CHOWN_LOG"'"'
}

@test "fix-user-config-owner: a tree the user does not own is chowned without following links" {
    stage_owner_script_tree
    run sh "$OWNER_SCRIPT" nobody nogroup "$OWNER_TREE"
    [ "$status" -eq 0 ]
    [ "$(cat "$CHOWN_LOG")" = "-Rh nobody:nogroup $OWNER_TREE" ]
}

@test "fix-user-config-owner chowns nothing it should not, and reports a refusal" {
    stage_owner_script_tree
    ln -s "$OWNER_TREE" "$BATS_TEST_TMPDIR/link"
    local name user dir
    while IFS='|' read -r name user dir; do
        run sh "$OWNER_SCRIPT" "$user" "$user" "${dir/TMP/$BATS_TEST_TMPDIR}"
        [ "$status" -eq 0 ] && [ ! -e "$CHOWN_LOG" ] || { echo "row: $name: $output"; return 1; }
    done <<ROWS
already owned|$(id -un)|TMP/owner_tree/helixscreen
root|root|TMP/owner_tree/helixscreen
empty user||TMP/owner_tree/helixscreen
missing directory|nobody|TMP/absent
no directory|nobody|
symlinked directory|nobody|TMP/link
ROWS
    mock_command_script "chown" 'exit 1'
    run sh "$OWNER_SCRIPT" nobody nogroup "$OWNER_TREE"
    [ "$status" -ne 0 ]
}

# Runs the real refresh script against a temp install: its unit directory is
# rewritten into the test tmpdir and systemctl, sleep and getent are stubbed.
# Args: service user. Sets IDIR_REFRESH and the owner tree under its fake home.
run_refresh_as() {
    stage_owner_script_tree
    local home="$BATS_TEST_TMPDIR/home"
    OWNER_TREE="$home/printer_data/config/helixscreen"
    mkdir -p "$OWNER_TREE"
    : > "$OWNER_TREE/settings.json"
    IDIR_REFRESH="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$IDIR_REFRESH/config" "$IDIR_REFRESH/bin" "$BATS_TEST_TMPDIR/units"
    printf 'x' > "$IDIR_REFRESH/bin/helix-screen"
    chmod +x "$IDIR_REFRESH/bin/helix-screen"
    : > "$IDIR_REFRESH/release_info.json"
    cp "$WORKTREE_ROOT/config/fix-user-config-owner.sh" "$IDIR_REFRESH/config/"
    sed "s|/etc/systemd/system|$BATS_TEST_TMPDIR/units|g" \
        "$WORKTREE_ROOT/config/refresh-service-units.sh" > "$IDIR_REFRESH/config/refresh-service-units.sh"
    printf 'User=%s\nGroup=%s\n%s' "$1" "$1" "${UNIT_EXTRA:-}" > "$BATS_TEST_TMPDIR/units/helixscreen.service"
    mock_command "systemctl" ""
    mock_command "sleep" ""
    mock_command_script "getent" "echo \"\$2:x:1:1::$home:/bin/sh\""
    run sh "$IDIR_REFRESH/config/refresh-service-units.sh"
}

# An update reaches the watcher units only through this refresh: the
# Moonraker path runs it from the update unit, and every helixscreen start
# runs it from ExecStartPre, the in-app self-update's included.
@test "refresh-service-units: an update installs the release's watcher units" {
    mkdir -p "$BATS_TEST_TMPDIR/opt/helixscreen/config"
    cp "$WORKTREE_ROOT/config/helixscreen-update.service" \
        "$WORKTREE_ROOT/config/helixscreen-update.path" "$BATS_TEST_TMPDIR/opt/helixscreen/config/"
    run_refresh_as nobody
    [ "$status" -eq 0 ]
    local unit="$BATS_TEST_TMPDIR/units/helixscreen-update.service"
    grep -qx 'SuccessExitStatus=SIGTERM' "$unit"
    grep -q "$BATS_TEST_TMPDIR/opt/helixscreen/config/refresh-service-units.sh" "$unit"
    run grep -nE '@@[A-Z_]+@@' "$unit" "$BATS_TEST_TMPDIR/units/helixscreen-update.path"
    [ "$status" -eq 1 ]
    grep -q 'ExecStartPre=+.*refresh-service-units.sh' "$WORKTREE_ROOT/config/helixscreen.service"
}

@test "refresh-service-units: repairs a wrongly owned config tree found under the service user's home" {
    run_refresh_as nobody
    [ "$status" -eq 0 ]
    [ "$(cat "$CHOWN_LOG")" = "-Rh nobody:nobody $OWNER_TREE" ]
}

@test "refresh-service-units: a refused chown never fails the service start" {
    run_refresh_as nobody
    mock_command_script "chown" 'exit 1'
    run sh "$IDIR_REFRESH/config/refresh-service-units.sh"
    [ "$status" -eq 0 ]
}

@test "refresh-service-units: ownership is repaired after the config restore" {
    run_refresh_as nobody
    rm -rf "$OWNER_TREE" "$CHOWN_LOG"
    printf 'mkdir -p "%s"\n' "$OWNER_TREE" > "$IDIR_REFRESH/config/restore-user-config.sh"
    run sh "$IDIR_REFRESH/config/refresh-service-units.sh"
    [ "$status" -eq 0 ]
    [ "$(cat "$CHOWN_LOG")" = "-Rh nobody:nobody $OWNER_TREE" ]
}

@test "refresh-service-units: the path recorded in the unit wins over the home directory" {
    local recorded="$BATS_TEST_TMPDIR/recorded/helixscreen"
    mkdir -p "$recorded"
    : > "$recorded/settings.json"
    UNIT_EXTRA="# HELIX_PD_HELIX=$recorded
"
    run_refresh_as nobody
    [ "$status" -eq 0 ]
    [ "$(cat "$CHOWN_LOG")" = "-Rh nobody:nobody $recorded" ]
}

# _is_self_update / HELIX_SELF_UPDATE skip logic

# Over a running instance "start" is a no-op that leaves the old binary up (#1106).
@test "start_service starts or restarts by whether an instance runs, and not during a self-update" {
    local log="$BATS_TEST_TMPDIR/calls" name fn self running want script
    mock_command_script "systemctl" "case \"\$*\" in *enable*) ;; *is-active*) [ -e '$log.running' ] ;; *restart*) echo restart >> '$log' ;; *start*) echo start >> '$log' ;; esac"
    mock_command_script "pidof" "[ -e '$log.running' ]"
    while IFS='|' read -r name fn self running want; do
        rm -f "$log" "$log.running"
        [ -z "$running" ] || touch "$log.running"
        HELIX_SELF_UPDATE="$self"
        export HELIX_SELF_UPDATE
        for script in "$INIT_SCRIPT_DEST" "$INSTALL_DIR/config/helixscreen.init"; do
            printf '#!/bin/sh\ncase "$1" in start|restart) echo "$1" >> "%s" ;; esac\n' "$log" > "$script"
            chmod +x "$script"
        done
        "$fn" >/dev/null 2>&1 || true
        [ "$(cat "$log" 2>/dev/null)" = "$want" ] || { echo "row: $name: ran '$(cat "$log" 2>/dev/null)', want '$want'"; return 1; }
    done <<'ROWS'
sysv self-update|start_service_sysv|1||
sysv stopped|start_service_sysv|||start
sysv running|start_service_sysv||yes|restart
U1 running|start_service_snapmaker_u1||yes|restart
systemd running|start_service_systemd||yes|restart
ROWS
}
