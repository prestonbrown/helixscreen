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

# =============================================================================
# install_service_systemd
# =============================================================================

@test "install_service_systemd: copies and templates service file" {
    create_service_template
    mock_command_script "systemctl" 'exit 0'
    setup_sudo_redirect
    KLIPPER_USER="biqu"

    install_service_systemd

    [ -f "$FAKE_SYSTEMD_DIR/helixscreen.service" ]
}

@test "install_service_systemd: missing template exits with error" {
    rm -f "$INSTALL_DIR/config/helixscreen.service"

    run install_service_systemd
    [ "$status" -ne 0 ]
}

@test "install_service_systemd: daemon-reload failure exits with error" {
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

@test "install_service_systemd: KLIPPER_USER sets the service user" {
    create_service_template
    mock_command_script "systemctl" 'exit 0'
    setup_sudo_redirect
    KLIPPER_USER="mks"

    install_service_systemd

    local dest="$FAKE_SYSTEMD_DIR/helixscreen.service"
    grep -q "User=mks" "$dest"
    grep -q "Group=mks" "$dest"
}

# =============================================================================
# install_service_sysv
# =============================================================================

@test "install_service_sysv: copies init script and sets executable" {
    create_init_template

    install_service_sysv

    [ -f "$INIT_SCRIPT_DEST" ]
    [ -x "$INIT_SCRIPT_DEST" ]
}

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

@test "install_service_sysv: an init path that links into a mod tree keeps its link and names INSTALL_DIR" {
    # Z-Mod links /etc/init.d/S80helixscreen to a script in its own tree and
    # re-creates that link at every boot, so the boot path runs the link target.
    create_init_template
    local target="$BATS_TEST_TMPDIR/zmod/.shell/root/S80helixscreen"
    mkdir -p "$(dirname "$target")"
    printf '#!/bin/sh\nDAEMON_DIR="/srv/helixscreen"\n' > "$target"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    ln -s "$target" "$INIT_SCRIPT_DEST"

    install_service_sysv

    [ -L "$INIT_SCRIPT_DEST" ]
    grep -q "DAEMON_DIR=\"$INSTALL_DIR\"" "$target"
    [ -x "$target" ]
}

@test "install_service_sysv: a relative init link keeps its link and its target names INSTALL_DIR" {
    create_init_template
    local target="$BATS_TEST_TMPDIR/zmod/.shell/root/S80helixscreen"
    mkdir -p "$(dirname "$target")"
    printf '#!/bin/sh\nDAEMON_DIR="/srv/helixscreen"\n' > "$target"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    ln -s ../../zmod/.shell/root/S80helixscreen "$INIT_SCRIPT_DEST"

    install_service_sysv

    [ -L "$INIT_SCRIPT_DEST" ]
    [ "$(readlink "$INIT_SCRIPT_DEST")" = ../../zmod/.shell/root/S80helixscreen ]
    grep -q "DAEMON_DIR=\"$INSTALL_DIR\"" "$target"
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

@test "install_service_sysv: uses correct INIT_SCRIPT_DEST" {
    create_init_template
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    mkdir -p "$(dirname "$INIT_SCRIPT_DEST")"

    install_service_sysv

    [ -f "$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen" ]
}

# =============================================================================
# Self-update: stale PLATFORM_HOOKS path migration
# =============================================================================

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

@test "install_service_sysv: self-update migrates stale PLATFORM_HOOKS path" {
    create_init_template   # fresh tarball (unused on self-update path)
    seed_installed_buggy_init
    HELIX_SELF_UPDATE=1

    install_service_sysv

    # Bad substring replaced
    refute grep -q 'assets/config/platform/hooks\.sh' "$INIT_SCRIPT_DEST"
    # Correct path written
    grep -q 'PLATFORM_HOOKS="\${DAEMON_DIR}/platform/hooks.sh"' "$INIT_SCRIPT_DEST"
}

@test "install_service_sysv: self-update preserves platform customizations" {
    create_init_template
    seed_installed_buggy_init
    HELIX_SELF_UPDATE=1

    install_service_sysv

    # Unrelated customization (e.g., ZMOD's platform_pre_start override) survives
    grep -q 'zmod-custom' "$INIT_SCRIPT_DEST"
    # Init script still executable after migration
    [ -x "$INIT_SCRIPT_DEST" ]
}

@test "install_service_sysv: self-update is a no-op when already migrated" {
    # Seed an init script that already has the correct path — migration
    # should not touch it, and certainly must not duplicate or corrupt it.
    cat > "$INIT_SCRIPT_DEST" << 'OKEOF'
#!/bin/sh
DAEMON_DIR="/opt/helixscreen"
PLATFORM_HOOKS="${DAEMON_DIR}/platform/hooks.sh"
OKEOF
    chmod +x "$INIT_SCRIPT_DEST"
    local before
    before=$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')
    HELIX_SELF_UPDATE=1

    install_service_sysv

    local after
    after=$(md5sum "$INIT_SCRIPT_DEST" | awk '{print $1}')
    [ "$before" = "$after" ]
}

@test "install_service_sysv: self-update adds the add-on tool directories to a bare PATH line" {
    cat > "$INIT_SCRIPT_DEST" << 'PATHEOF'
#!/bin/sh
export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}"
platform_pre_start() { echo "zmod-custom" > /tmp/marker; }
PATHEOF
    HELIX_SELF_UPDATE=1

    install_service_sysv

    grep -qxF 'export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}:/usr/local/bin:/opt/bin:/opt/sbin"' "$INIT_SCRIPT_DEST"
    grep -q 'zmod-custom' "$INIT_SCRIPT_DEST"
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

@test "_sed_inplace: reports a failed edit" {
    seed_bare_path_init
    fake_sed_that_empties_on_write

    run _sed_inplace 's|bin|BIN|' "$INIT_SCRIPT_DEST"
    [ "$status" -ne 0 ]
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

@test "_sed_inplace: an edit that changes nothing does not replace the file" {
    command -v cmp >/dev/null 2>&1 || skip "no cmp (a BusyBox built without the applet)"
    seed_bare_path_init
    local inode
    inode=$(stat -c %i "$INIT_SCRIPT_DEST")

    run _sed_inplace 's|no-such-text|other|' "$INIT_SCRIPT_DEST"

    [ "$status" -eq 0 ]
    [ "$inode" = "$(stat -c %i "$INIT_SCRIPT_DEST")" ]
    [ -z "$(ls -A "$(dirname "$INIT_SCRIPT_DEST")" | grep -v '^S99helixscreen$')" ]
}

@test "install_service_sysv: the bare PATH rewrite keeps the init script executable" {
    seed_bare_path_init
    HELIX_SELF_UPDATE=1

    install_service_sysv

    grep -qxF 'export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}:/usr/local/bin:/opt/bin:/opt/sbin"' "$INIT_SCRIPT_DEST"
    [ "$(stat -c %a "$INIT_SCRIPT_DEST")" = 755 ]
    [ -z "$(ls -A "$(dirname "$INIT_SCRIPT_DEST")" | grep -v '^S99helixscreen$')" ]
}

@test "install_service_sysv: the bare PATH rewrite edits a symlinked init script at its target" {
    local target="$BATS_TEST_TMPDIR/mod/S80helixscreen"
    mkdir -p "$(dirname "$target")"
    seed_bare_path_init
    mv "$INIT_SCRIPT_DEST" "$target"
    ln -s "$target" "$INIT_SCRIPT_DEST"
    HELIX_SELF_UPDATE=1

    install_service_sysv

    [ -L "$INIT_SCRIPT_DEST" ]
    [ "$(readlink "$INIT_SCRIPT_DEST")" = "$target" ]
    grep -qxF 'export PATH="/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-}:/usr/local/bin:/opt/bin:/opt/sbin"' "$target"
    [ -x "$target" ]
}

@test "install_service_sysv: self-update does not overwrite init script from tarball" {
    # Core #314 guarantee: self-update must NOT clobber the installed init
    # script with the fresh tarball copy, even while doing the surgical sed.
    create_init_template
    seed_installed_buggy_init
    HELIX_SELF_UPDATE=1

    install_service_sysv

    # The tarball template has "Usage:" text; the installed (seeded) file does not.
    ! grep -q 'Usage: \$0' "$INIT_SCRIPT_DEST"
}

@test "install_service_sysv: fresh install does not need migration path" {
    # On a fresh install (no HELIX_SELF_UPDATE), the full tarball copy runs
    # and the fixed path is already present — no buggy substring should exist.
    create_init_template
    unset HELIX_SELF_UPDATE

    install_service_sysv

    ! grep -q 'assets/config/platform/hooks\.sh' "$INIT_SCRIPT_DEST"
}

# =============================================================================
# install_service (dispatcher)
# =============================================================================

@test "install_service: INIT_SYSTEM=systemd calls systemd path" {
    INIT_SYSTEM="systemd"
    create_service_template
    mock_command_script "systemctl" 'exit 0'
    setup_sudo_redirect

    install_service "pi"

    [ -f "$FAKE_SYSTEMD_DIR/helixscreen.service" ]
}

@test "install_service: INIT_SYSTEM=sysv calls sysv path" {
    INIT_SYSTEM="sysv"
    create_init_template

    install_service "ad5m"

    [ -f "$INIT_SCRIPT_DEST" ]
    [ -x "$INIT_SCRIPT_DEST" ]
}

# =============================================================================
# install_service: mod-managed host
#
# The mod does not start the payload, so the installer installs its own
# service. set_install_paths points INIT_SCRIPT_DEST at the mod chroot's
# /etc/init.d; install_service must take the ordinary SysV path and land the
# script there, creating the directory, which a stock rig does not have.
# =============================================================================

@test "install_service: mod-managed host installs into the chroot init.d" {
    HOST_SERVICE_MECHANISM="mod-managed"
    INIT_SYSTEM="sysv"
    create_init_template
    HOST_MOD_CHROOT="$BATS_TEST_TMPDIR/usr/data/.mod/.forge-x"
    # Deliberately NOT pre-created: the installer owns creating it.
    INIT_SCRIPT_DEST="$HOST_MOD_CHROOT/etc/init.d/S80helixscreen"

    run install_service "ad5x"
    [ "$status" -eq 0 ]
    [ -f "$INIT_SCRIPT_DEST" ]
    [ -x "$INIT_SCRIPT_DEST" ]
}

@test "install_service: mod-managed host creates the absent chroot init.d dir" {
    # The directory being absent is what leaves the mod's start.sh loop with
    # nothing to run, so creating it is the load-bearing half of the install.
    HOST_SERVICE_MECHANISM="mod-managed"
    INIT_SYSTEM="sysv"
    create_init_template
    HOST_MOD_CHROOT="$BATS_TEST_TMPDIR/usr/data/.mod/.forge-x"
    mkdir -p "$HOST_MOD_CHROOT/etc"
    [ ! -d "$HOST_MOD_CHROOT/etc/init.d" ]
    INIT_SCRIPT_DEST="$HOST_MOD_CHROOT/etc/init.d/S80helixscreen"

    install_service "ad5x"

    [ -d "$HOST_MOD_CHROOT/etc/init.d" ]
    [ -f "$INIT_SCRIPT_DEST" ]
}

@test "install_service: mod-managed host writes no systemd unit" {
    # Mod hosts are SysV; a unit file would be dead weight in the mod's tree.
    HOST_SERVICE_MECHANISM="mod-managed"
    INIT_SYSTEM="sysv"
    create_init_template
    create_service_template
    setup_sudo_redirect
    HOST_MOD_CHROOT="$BATS_TEST_TMPDIR/usr/data/.mod/.forge-x"
    INIT_SCRIPT_DEST="$HOST_MOD_CHROOT/etc/init.d/S80helixscreen"

    install_service "ad5x"

    [ ! -f "$FAKE_SYSTEMD_DIR/helixscreen.service" ]
}

@test "install_service: a plain host still installs the init script (control)" {
    # host_profile.sh initializes the mechanism to "systemd" at source time;
    # only a probed mod host flips it to mod-managed. The dispatcher must
    # still reach the sysv path for everyone else.
    HOST_SERVICE_MECHANISM="systemd"
    INIT_SYSTEM="sysv"
    create_init_template

    install_service "ad5m"

    [ -f "$INIT_SCRIPT_DEST" ]
}

# =============================================================================
# stop_service
# =============================================================================

@test "stop_service: systemd calls systemctl stop" {
    INIT_SYSTEM="systemd"
    local stop_called="$BATS_TEST_TMPDIR/stop_called"
    mock_command_script "systemctl" '
        case "$*" in
            *is-active*) exit 0 ;;
            *stop*) touch "'"$stop_called"'"; exit 0 ;;
            *) exit 0 ;;
        esac
    '

    stop_service

    [ -f "$stop_called" ]
}

@test "stop_service: sysv calls init script stop" {
    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
    # Create executable init script that records stop call
    local stop_called="$BATS_TEST_TMPDIR/sysv_stop_called"
    cat > "$INIT_SCRIPT_DEST" << STOPEOF
#!/bin/sh
case "\$1" in
    stop) touch "$stop_called" ;;
esac
STOPEOF
    chmod +x "$INIT_SCRIPT_DEST"

    # Mock killall/kill to prevent actual process kills
    mock_command "killall" ""
    mock_command_script "pidof" 'exit 1'

    stop_service

    [ -f "$stop_called" ]
}

@test "stop_service: sysv checks all HELIX_INIT_SCRIPTS" {
    INIT_SYSTEM="sysv"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/nonexistent"
    local alt_script="$BATS_TEST_TMPDIR/etc/init.d/S80helixscreen"
    local alt_called="$BATS_TEST_TMPDIR/alt_stop_called"
    mkdir -p "$(dirname "$alt_script")"
    cat > "$alt_script" << ALTEOF
#!/bin/sh
case "\$1" in
    stop) touch "$alt_called" ;;
esac
ALTEOF
    chmod +x "$alt_script"
    HELIX_INIT_SCRIPTS="$alt_script"

    # Mock killall/kill
    mock_command "killall" ""
    mock_command_script "pidof" 'exit 1'

    stop_service

    [ -f "$alt_called" ]
}

@test "stop_service: failures are suppressed (|| true pattern)" {
    INIT_SYSTEM="systemd"
    # systemctl is-active says running, but stop fails
    mock_command_script "systemctl" '
        case "$*" in
            *is-active*) exit 0 ;;
            *stop*) exit 1 ;;
            *) exit 0 ;;
        esac
    '

    # Should not exit with error despite stop failure
    run stop_service
    [ "$status" -eq 0 ]
}

# =============================================================================
# deploy_platform_hooks
# =============================================================================

@test "deploy_platform_hooks: copies hooks file for known platform" {
    local hooks_src="$INSTALL_DIR/assets/config/platform/hooks-pi.sh"
    mkdir -p "$(dirname "$hooks_src")"
    echo '#!/bin/sh' > "$hooks_src"
    echo 'platform_pre_start() { :; }' >> "$hooks_src"

    deploy_platform_hooks "$INSTALL_DIR" "pi"

    [ -f "$INSTALL_DIR/platform/hooks.sh" ]
    [ -x "$INSTALL_DIR/platform/hooks.sh" ]
}

@test "deploy_platform_hooks: no hooks file returns 0" {
    # No hooks file created for this platform
    run deploy_platform_hooks "$INSTALL_DIR" "unknown-platform"
    [ "$status" -eq 0 ]
}

# Regression: tarball ships hooks under assets/config/platform/, not config/platform/.
# Before the fix, deploy_platform_hooks looked in config/platform/ and silently
# emitted "No platform hooks for: <platform>" on every sysv install because the
# tarball never put anything there.
@test "deploy_platform_hooks: looks under assets/config/platform (not legacy config/platform)" {
    # Only the NEW tarball location is populated; legacy location stays empty.
    local tarball_src="$INSTALL_DIR/assets/config/platform/hooks-k2.sh"
    mkdir -p "$(dirname "$tarball_src")"
    cat > "$tarball_src" << 'EOF'
#!/bin/sh
platform_stop_competing_uis() { /etc/init.d/app stop; }
EOF

    deploy_platform_hooks "$INSTALL_DIR" "k2"

    [ -f "$INSTALL_DIR/platform/hooks.sh" ]
    grep -q '/etc/init.d/app stop' "$INSTALL_DIR/platform/hooks.sh"
}

@test "deploy_platform_hooks: legacy config/platform/ is NOT consulted" {
    # Stash a decoy at the OLD path; deploy must NOT pick it up.
    local decoy="$INSTALL_DIR/config/platform/hooks-k2.sh"
    mkdir -p "$(dirname "$decoy")"
    echo 'exit 42' > "$decoy"

    run deploy_platform_hooks "$INSTALL_DIR" "k2"

    # Tarball location empty → warn and return 0 (no hooks deployed).
    [ "$status" -eq 0 ]
    [ ! -f "$INSTALL_DIR/platform/hooks.sh" ]
}

@test "deploy_platform_hooks: creates platform directory if needed" {
    local hooks_src="$INSTALL_DIR/assets/config/platform/hooks-k1.sh"
    mkdir -p "$(dirname "$hooks_src")"
    echo '#!/bin/sh' > "$hooks_src"

    # Ensure platform dir does not exist
    rm -rf "$INSTALL_DIR/platform"

    deploy_platform_hooks "$INSTALL_DIR" "k1"

    [ -d "$INSTALL_DIR/platform" ]
    [ -f "$INSTALL_DIR/platform/hooks.sh" ]
}

# =============================================================================
# fix_install_ownership
# =============================================================================

@test "fix_install_ownership: non-root user chowns config directory" {
    KLIPPER_USER="biqu"
    mkdir -p "$INSTALL_DIR/config"
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    fix_install_ownership

    [ -f "$chown_log" ]
    grep -q "biqu:biqu" "$chown_log"
    grep -q "$INSTALL_DIR" "$chown_log"
}

# Root's --same-owner extract restores the numeric uid/gid baked into the
# release tarball, which need not exist in the device's /etc/passwd. The root
# case must normalise the tree to root:root.
@test "fix_install_ownership: root user normalises the tree to root:root" {
    KLIPPER_USER="root"
    mkdir -p "$INSTALL_DIR/config"
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    fix_install_ownership

    [ -f "$chown_log" ]
    grep -q "root:root" "$chown_log"
    grep -q "$INSTALL_DIR" "$chown_log"
}

@test "fix_install_ownership: root repair follows no symlinks out of INSTALL_DIR" {
    KLIPPER_USER="root"
    mkdir -p "$INSTALL_DIR/config"
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    fix_install_ownership

    # -h keeps chown on the symlink itself rather than its target, which may
    # live outside INSTALL_DIR (printer_data config symlinks do exactly that).
    grep -q -- "-Rh" "$chown_log"
}

@test "fix_install_ownership: empty KLIPPER_USER is a no-op" {
    KLIPPER_USER=""
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    fix_install_ownership

    [ ! -f "$chown_log" ]
}

@test "fix_install_ownership: missing INSTALL_DIR is a no-op even for root" {
    KLIPPER_USER="root"
    INSTALL_DIR="$BATS_TEST_TMPDIR/definitely/not/here"
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    fix_install_ownership

    [ ! -f "$chown_log" ]
}

@test "fix_install_ownership: missing config dir does not crash" {
    KLIPPER_USER="biqu"
    rm -rf "$INSTALL_DIR/config"
    mock_command "chown" ""

    run fix_install_ownership
    [ "$status" -eq 0 ]
}

@test "fix_install_ownership: succeeds without sudo when files are user-owned" {
    # Self-update scenario: config is already owned by the user, so bare chown
    # succeeds and sudo is never invoked.
    KLIPPER_USER="biqu"
    SUDO="sudo_should_not_be_called"
    mkdir -p "$INSTALL_DIR/config"

    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"; exit 0'

    run fix_install_ownership
    [ "$status" -eq 0 ]
    [ -f "$chown_log" ]
    grep -q "biqu:biqu" "$chown_log"
}

@test "fix_install_ownership: falls back to sudo when bare chown fails" {
    # Fresh install scenario: config is root-owned, bare chown fails,
    # $SUDO chown succeeds.
    KLIPPER_USER="biqu"
    mkdir -p "$INSTALL_DIR/config"

    local sudo_log="$BATS_TEST_TMPDIR/sudo_log"
    # chown without sudo fails; sudo wrapper records the call
    mock_command_script "chown" 'exit 1'
    mock_command_script "sudo" 'echo "$@" >> "'"$sudo_log"'"; exit 0'
    SUDO="$BATS_TEST_TMPDIR/bin/sudo"

    run fix_install_ownership
    [ "$status" -eq 0 ]
    [ -f "$sudo_log" ]
    grep -q "chown" "$sudo_log"
}

@test "fix_install_ownership: survives when both chown and sudo fail (NoNewPrivileges)" {
    # NoNewPrivileges scenario: bare chown fails AND sudo is blocked.
    # The || true must prevent set -eu from killing the script.
    KLIPPER_USER="biqu"
    mkdir -p "$INSTALL_DIR/config"

    mock_command_fail "chown"
    mock_command_fail "sudo"
    SUDO="$BATS_TEST_TMPDIR/bin/sudo"

    run fix_install_ownership
    [ "$status" -eq 0 ]
}

# =============================================================================
# fix_user_config_ownership
# =============================================================================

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

@test "fix_user_config_ownership: empty KLIPPER_USER is a no-op" {
    KLIPPER_USER=""
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    stage_user_config_dir
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    run fix_user_config_ownership
    [ "$status" -eq 0 ]
    [ ! -e "$chown_log" ]
}

# On the U1 printer_data belongs to lava while the service runs as root: a root
# service must not take the tree back.
@test "fix_user_config_ownership: a root service user leaves the tree alone" {
    KLIPPER_USER="root"
    KLIPPER_GROUP="root"
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    stage_user_config_dir
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    run fix_user_config_ownership
    [ "$status" -eq 0 ]
    [ ! -e "$chown_log" ]
}

@test "fix_user_config_ownership: no config directory on disk is a no-op" {
    KLIPPER_USER="nobody"
    install_owner_script
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/qidi"
    mkdir -p "$KLIPPER_HOME/printer_data/config"
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    run fix_user_config_ownership
    [ "$status" -eq 0 ]
    [ ! -e "$chown_log" ]
}

@test "fix_user_config_ownership: no known Klipper config dir is a no-op" {
    KLIPPER_USER="nobody"
    install_owner_script
    KLIPPER_HOME=""
    unset KLIPPER_CONFIG_DIR
    local chown_log="$BATS_TEST_TMPDIR/chown_log"
    mock_command_script "chown" 'echo "$@" >> "'"$chown_log"'"'

    run fix_user_config_ownership
    [ "$status" -eq 0 ]
    [ ! -e "$chown_log" ]
}

@test "the install path repairs user config ownership after its last config write and before the first start" {
    local main="$WORKTREE_ROOT/scripts/lib/installer/main.sh"
    local fix last_write start
    fix=$(grep -n '^    fix_user_config_ownership$' "$main" | cut -d: -f1)
    start=$(grep -n '^    start_service "\$platform"$' "$main" | head -1 | cut -d: -f1)
    last_write=$(head -n "$start" "$main" | grep -nE '^    (setup_config_symlink|seed_update_channel)( |$)' | tail -1 | cut -d: -f1)

    [ -n "$fix" ] && [ -n "$last_write" ] && [ -n "$start" ]
    [ "$fix" -gt "$last_write" ]
    [ "$fix" -lt "$start" ]
}

# =============================================================================
# fix-user-config-owner.sh and its start-time caller
# =============================================================================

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

@test "fix-user-config-owner: a tree already owned by the user gets no chown" {
    stage_owner_script_tree
    run sh "$OWNER_SCRIPT" "$(id -un)" "$(id -gn)" "$OWNER_TREE"
    [ "$status" -eq 0 ]
    [ ! -e "$CHOWN_LOG" ]
}

@test "fix-user-config-owner: root, empty user and a missing directory do nothing" {
    stage_owner_script_tree
    run sh "$OWNER_SCRIPT" root root "$OWNER_TREE"
    [ "$status" -eq 0 ]
    run sh "$OWNER_SCRIPT" "" "" "$OWNER_TREE"
    [ "$status" -eq 0 ]
    run sh "$OWNER_SCRIPT" nobody nogroup "$BATS_TEST_TMPDIR/absent"
    [ "$status" -eq 0 ]
    run sh "$OWNER_SCRIPT" nobody nogroup ""
    [ "$status" -eq 0 ]
    [ ! -e "$CHOWN_LOG" ]
}

# With find always reporting a wrong owner, only the guards stand before chown.
@test "fix-user-config-owner: an empty user or missing directory stops before the owner check" {
    stage_owner_script_tree
    mock_command_script "find" 'echo mismatch'
    run sh "$OWNER_SCRIPT" "" "" "$OWNER_TREE"
    [ "$status" -eq 0 ]
    run sh "$OWNER_SCRIPT" nobody nogroup "$BATS_TEST_TMPDIR/absent"
    [ "$status" -eq 0 ]
    [ ! -e "$CHOWN_LOG" ]
}

@test "fix-user-config-owner: a symlinked directory is left alone" {
    stage_owner_script_tree
    ln -s "$OWNER_TREE" "$BATS_TEST_TMPDIR/link"
    run sh "$OWNER_SCRIPT" nobody nogroup "$BATS_TEST_TMPDIR/link"
    [ "$status" -eq 0 ]
    [ ! -e "$CHOWN_LOG" ]
}

@test "fix-user-config-owner: a refused chown is reported so a caller can retry" {
    stage_owner_script_tree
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

@test "refresh-service-units: a root service user repairs nothing" {
    run_refresh_as root
    [ "$status" -eq 0 ]
    [ ! -e "$CHOWN_LOG" ]
}

@test "refresh-service-units: a refused chown never fails the service start" {
    run_refresh_as nobody
    mock_command_script "chown" 'exit 1'
    run sh "$IDIR_REFRESH/config/refresh-service-units.sh"
    [ "$status" -eq 0 ]
}

@test "refresh-service-units: ownership is repaired after the config restore" {
    local script="$WORKTREE_ROOT/config/refresh-service-units.sh" restore repair
    restore=$(grep -nE '^restore_config_symlinks$|restore-user-config\.sh" \|\| true$' "$script" | tail -1 | cut -d: -f1)
    repair=$(grep -n 'fix-user-config-owner\.sh" "\${USER_VAL' "$script" | cut -d: -f1)
    [ -n "$restore" ] && [ -n "$repair" ]
    [ "$repair" -gt "$restore" ]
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

# =============================================================================
# _is_self_update / HELIX_SELF_UPDATE skip logic
# =============================================================================

@test "stop_service: sysv self-update skips stop" {
    INIT_SYSTEM="sysv"
    export HELIX_SELF_UPDATE=1
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
    local stop_called="$BATS_TEST_TMPDIR/sysv_stop_called"
    cat > "$INIT_SCRIPT_DEST" << STOPEOF
#!/bin/sh
case "\$1" in
    stop) touch "$stop_called" ;;
esac
STOPEOF
    chmod +x "$INIT_SCRIPT_DEST"

    mock_command "killall" ""
    mock_command_script "pidof" 'exit 1'

    stop_service

    # Init stop must NOT have been called
    [ ! -f "$stop_called" ]
}

@test "stop_service: sysv without self-update still stops" {
    INIT_SYSTEM="sysv"
    unset HELIX_SELF_UPDATE
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
    local stop_called="$BATS_TEST_TMPDIR/sysv_stop_called"
    cat > "$INIT_SCRIPT_DEST" << STOPEOF
#!/bin/sh
case "\$1" in
    stop) touch "$stop_called" ;;
esac
STOPEOF
    chmod +x "$INIT_SCRIPT_DEST"

    mock_command "killall" ""
    mock_command_script "pidof" 'exit 1'

    stop_service

    [ -f "$stop_called" ]
}

@test "start_service_sysv: self-update skips start" {
    export HELIX_SELF_UPDATE=1
    local start_called="$BATS_TEST_TMPDIR/sysv_start_called"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
    cat > "$INIT_SCRIPT_DEST" << STARTEOF
#!/bin/sh
case "\$1" in
    start) touch "$start_called" ;;
    status) exit 0 ;;
esac
STARTEOF
    chmod +x "$INIT_SCRIPT_DEST"

    start_service_sysv

    [ ! -f "$start_called" ]
}

@test "start_service_sysv: without self-update starts normally" {
    unset HELIX_SELF_UPDATE
    local start_called="$BATS_TEST_TMPDIR/sysv_start_called"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
    cat > "$INIT_SCRIPT_DEST" << STARTEOF
#!/bin/sh
case "\$1" in
    start) touch "$start_called" ;;
    status) exit 0 ;;
esac
STARTEOF
    chmod +x "$INIT_SCRIPT_DEST"
    # No instance running -> plain start, not restart
    mock_command_script "pidof" 'exit 1'

    start_service_sysv

    [ -f "$start_called" ]
}

@test "start_service_sysv: restarts when an instance is already running (#1106)" {
    unset HELIX_SELF_UPDATE
    local start_called="$BATS_TEST_TMPDIR/sysv_start_called"
    local restart_called="$BATS_TEST_TMPDIR/sysv_restart_called"
    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/etc/init.d/S99helixscreen"
    cat > "$INIT_SCRIPT_DEST" << STARTEOF
#!/bin/sh
case "\$1" in
    start) touch "$start_called" ;;
    restart) touch "$restart_called" ;;
    status) exit 0 ;;
esac
STARTEOF
    chmod +x "$INIT_SCRIPT_DEST"
    # Old instance still running: "start" would be a no-op and leave the old
    # binary in place — the installer must restart instead
    mock_command_script "pidof" 'exit 0'

    start_service_sysv

    [ -f "$restart_called" ]
    [ ! -f "$start_called" ]
}

@test "start_service_snapmaker_u1: restarts when an instance is already running (#1106)" {
    unset HELIX_SELF_UPDATE
    local start_called="$BATS_TEST_TMPDIR/u1_start_called"
    local restart_called="$BATS_TEST_TMPDIR/u1_restart_called"
    cat > "$INSTALL_DIR/config/helixscreen.init" << STARTEOF
#!/bin/sh
case "\$1" in
    start) touch "$start_called" ;;
    restart) touch "$restart_called" ;;
    status) exit 0 ;;
esac
STARTEOF
    chmod +x "$INSTALL_DIR/config/helixscreen.init"
    mock_command_script "pidof" 'exit 0'

    start_service_snapmaker_u1

    [ -f "$restart_called" ]
    [ ! -f "$start_called" ]
}

@test "start_service_systemd: restarts when the service is already active (#1106)" {
    unset HELIX_SELF_UPDATE
    local start_called="$BATS_TEST_TMPDIR/systemd_start_called"
    local restart_called="$BATS_TEST_TMPDIR/systemd_restart_called"
    mock_command_script "systemctl" '
        case "$*" in
            *enable*) exit 0 ;;
            *is-active*) exit 0 ;;
            *restart*) touch "'"$restart_called"'"; exit 0 ;;
            *start*) touch "'"$start_called"'"; exit 0 ;;
            *) exit 0 ;;
        esac
    '

    start_service_systemd

    [ -f "$restart_called" ]
    [ ! -f "$start_called" ]
}

@test "stop_service: systemd skips stop during self-update (NoNewPrivs fallback)" {
    INIT_SYSTEM="systemd"
    export HELIX_SELF_UPDATE=1
    local stop_called="$BATS_TEST_TMPDIR/stop_called"
    mock_command_script "systemctl" '
        case "$*" in
            *is-active*) exit 0 ;;
            *stop*) touch "'"$stop_called"'"; exit 0 ;;
            *) exit 0 ;;
        esac
    '

    stop_service

    # _has_no_new_privs() falls back to _is_self_update() when /proc doesn't show
    # NoNewPrivs — so self-update skips stop (watchdog handles restart)
    [ ! -f "$stop_called" ]
}
