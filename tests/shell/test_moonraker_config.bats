#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for moonraker configuration mutations (moonraker.sh)
# Covers add/migrate/write/configure/restart/remove for update_manager sections.
# (Path detection tests are in test_moonraker_paths.bats)

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    skip_line_tracking

    # Source modules (reset source guards so each test gets a fresh load).
    # platform.sh provides helix_self_update_asset(), which write_release_info()
    # calls to resolve the Moonraker self-update asset name.
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_MOONRAKER_SOURCED _HELIX_PLATFORM_SOURCED _HELIX_RELEASE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    # host_profile.sh: the mod-ownership guard add_update_manager_section calls
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # helix_print_conf.sh: helix_rewrite_conf, which every conf edit goes through
    unset _HELIX_PRINT_CONF_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"
    # release.sh: _has_real_curl, which moonraker_request calls
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"

    # Set required globals
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export KLIPPER_HOME=""
    export PLATFORM=""

    mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/bin"

    # No Moonraker source tree by default, so moonraker_asset_name_support()
    # reports "undetermined" and configure_moonraker_updates() keeps its
    # pre-gate behaviour. Tests that exercise the gate set this explicitly via
    # fake_moonraker_src(). Without the override the probe would find whatever
    # Moonraker happens to be installed on the machine running the suite.
    export MOONRAKER_SRC_PATHS=""

    # moonraker.sh edits conf files with GNU-style `sed -i EXPR FILE`, which BSD
    # sed misreads as a backup suffix. The shim makes the GNU form work here, so
    # macOS exercises the same branch the Linux devices take.
    install_gnu_sed_shim

    # Configuring the stanza ends in restart_moonraker, a wait of up to ten
    # seconds on Moonraker's answers. Every case but the restart ones below
    # (stage_moonraker_on_port) runs on a restart that does nothing.
    REAL_RESTART_MOONRAKER=$(declare -f restart_moonraker)
    restart_moonraker() { :; }
}

# Helper: create a moonraker.conf with basic content
create_moonraker_conf() {
    local conf="$1"
    mkdir -p "$(dirname "$conf")"
    cat > "$conf" << 'CONF'
[server]
host: 0.0.0.0
port: 7125

[authorization]
trusted_clients:
    127.0.0.1

[update_manager mainsail]
type: web
channel: stable
repo: mainsail-crew/mainsail
path: ~/mainsail
CONF
}

# Helper: create a moonraker.conf with existing helixscreen web section
create_moonraker_conf_with_helix() {
    local conf="$1"
    create_moonraker_conf "$conf"
    cat >> "$conf" << 'CONF'

# HelixScreen Update Manager
# Added by HelixScreen installer - enables one-click updates from Mainsail/Fluidd
[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: /opt/helixscreen
persistent_files:
    config/settings.json
    config/.disabled_services
CONF
}

# Helper: create a moonraker.conf with old git_repo section
create_moonraker_conf_with_git_repo() {
    local conf="$1"
    create_moonraker_conf "$conf"
    cat >> "$conf" << 'CONF'

[update_manager helixscreen]
type: git_repo
channel: stable
path: ~/helixscreen-repo
origin: https://github.com/prestonbrown/helixscreen.git
primary_branch: main
managed_services: helixscreen
install_script: scripts/install.sh
CONF
}

# Helper: point find_moonraker_conf at our test directory
setup_moonraker_home() {
    local conf_dir="$BATS_TEST_TMPDIR/home/testuser/printer_data/config"
    mkdir -p "$conf_dir"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/testuser"
    export KLIPPER_HOME
    echo "$conf_dir/moonraker.conf"
}

# Helper: build a fake Moonraker source tree and point MOONRAKER_SRC_PATHS at it.
# Args: $1 = update_manager module filename (net_deploy.py / zip_deploy.py / ...)
#       $2 = module body (optional; include "asset_name" to signal support)
#       $3 = layout: "checkout" (default, <root>/moonraker/components/...),
#            "package" (<root>/components/...), or
#            "nested"  (<root>/moonraker/moonraker/components/...)
# Echoes the source root.
fake_moonraker_src() {
    local module="$1"
    local body="${2:-}"
    local layout="${3:-checkout}"
    local root="$BATS_TEST_TMPDIR/moonraker-src"
    local um

    if [ "$layout" = "package" ]; then
        um="$root/components/update_manager"
    elif [ "$layout" = "nested" ]; then
        um="$root/moonraker/moonraker/components/update_manager"
    else
        um="$root/moonraker/components/update_manager"
    fi

    mkdir -p "$um"
    # Every real layout has these siblings; include them so a probe that keys
    # off "some file exists" rather than the specific module would be caught.
    : > "$um/__init__.py"
    : > "$um/update_manager.py"
    : > "$um/app_deploy.py"
    : > "$um/git_deploy.py"
    printf '%s\n' "$body" > "$um/$module"

    MOONRAKER_SRC_PATHS="$root"
    export MOONRAKER_SRC_PATHS
    echo "$root"
}

# Negative assertions here use refute_grep/refute from tests/shell/helpers.bash,
# never inline `! grep -q …`: the `!` reserved word suppresses errexit, so a
# mid-test negative assertion is silently swallowed and only the LAST command
# decides the result.

# Body of a modern net_deploy.py — the decisive token is asset_name.
NET_DEPLOY_MODERN='class NetDeploy(AppDeploy):
    async def _get_remote_version(self):
        asset_name = self.release_info.get("asset_name")
        release_asset = assets[0]'

# Body of a net_deploy.py from a fork that stripped asset_name handling.
NET_DEPLOY_NO_ASSET='class NetDeploy(AppDeploy):
    async def _get_remote_version(self):
        release_asset = result.get("assets", [{}])[0]'

# =============================================================================
# find_moonraker_update_manager_dir / moonraker_asset_name_support
# =============================================================================

@test "find_moonraker_update_manager_dir: finds Creality's nested repo layout" {
    # Measured on a K1C (192.168.30.182, Moonraker v0.10.0-10): the install dir
    # is /usr/data/moonraker, the git repo is cloned to
    # /usr/data/moonraker/moonraker, and the python package sits one level below
    # that, so update_manager lives at
    #   /usr/data/moonraker/moonraker/moonraker/components/update_manager
    # Neither the plain-checkout nor the package form reaches it. Before this
    # layout was covered the probe returned "undetermined" on every K1/K2 --
    # the platforms the gate exists to protect.
    # Discard the helper's stdout rather than capturing it: command
    # substitution would run it in a subshell and its `export
    # MOONRAKER_SRC_PATHS` would never reach us. The root is deterministic.
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" "nested" >/dev/null
    local root="$BATS_TEST_TMPDIR/moonraker-src"

    run find_moonraker_update_manager_dir
    [ "$status" -eq 0 ]
    [ "$output" = "$root/moonraker/moonraker/components/update_manager" ]
}

@test "moonraker_asset_name_support: Creality nested layout resolves, not undetermined" {
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" "nested" >/dev/null

    run moonraker_asset_name_support
    [ "$status" -eq 0 ]
    [ "$output" = "supported" ]
}

@test "moonraker_asset_name_support: nested layout without asset_name is unsupported" {
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_NO_ASSET" "nested" >/dev/null

    run moonraker_asset_name_support
    [ "$status" -eq 0 ]
    [ "$output" = "unsupported" ]
}

@test "moonraker_asset_name_support: net_deploy.py containing asset_name is supported" {
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" >/dev/null

    run moonraker_asset_name_support
    [ "$status" -eq 0 ]
    [ "$output" = "supported" ]
}

@test "moonraker_asset_name_support: net_deploy.py without asset_name is unsupported" {
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_NO_ASSET" >/dev/null

    run moonraker_asset_name_support
    [ "$output" = "unsupported" ]
}

@test "moonraker_asset_name_support: zip_deploy.py only is unsupported" {
    # Pre-530f1c2016 Moonraker (Snapmaker U1 ships exactly this today).
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null

    run moonraker_asset_name_support
    [ "$output" = "unsupported" ]
}

@test "moonraker_asset_name_support: web_deploy.py only is unsupported" {
    fake_moonraker_src "web_deploy.py" "class WebClientDeploy(BaseDeploy): pass" >/dev/null

    run moonraker_asset_name_support
    [ "$output" = "unsupported" ]
}

@test "moonraker_asset_name_support: no Moonraker source found is undetermined" {
    MOONRAKER_SRC_PATHS="/nonexistent/moonraker"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/nonexistent"

    run moonraker_asset_name_support
    [ "$output" = "undetermined" ]
}

@test "moonraker_asset_name_support: unknown module set is undetermined, not a guess" {
    # update_manager package present but neither net_/zip_/web_deploy.py.
    fake_moonraker_src "future_deploy.py" "asset_name = 1" >/dev/null

    run moonraker_asset_name_support
    [ "$output" = "undetermined" ]
}

@test "moonraker_asset_name_support: package layout (<root>/components) is probed too" {
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" "package" >/dev/null

    run moonraker_asset_name_support
    [ "$output" = "supported" ]
}

@test "find_moonraker_update_manager_dir: KLIPPER_HOME wins over the static list" {
    # Static list points at an old zip_deploy tree...
    fake_moonraker_src "zip_deploy.py" "old" >/dev/null

    # ...but the detected Klipper user's home has a modern one.
    KLIPPER_HOME="$BATS_TEST_TMPDIR/home/klipperuser"
    local um="$KLIPPER_HOME/moonraker/moonraker/components/update_manager"
    mkdir -p "$um"
    printf '%s\n' "$NET_DEPLOY_MODERN" > "$um/net_deploy.py"

    run find_moonraker_update_manager_dir
    [ "$output" = "$um" ]

    run moonraker_asset_name_support
    [ "$output" = "supported" ]
}

@test "find_moonraker_update_manager_dir: finds Moonraker running in a Forge-X chroot" {
    # The running process names /root/moonraker-env/... inside its own root,
    # which is /data/.mod/.forge-x from here.
    local root="$BATS_TEST_TMPDIR/fx"
    local chroot="$root/data/.mod/.forge-x"
    mkdir -p "$chroot/root/moonraker-env/moonraker/components/update_manager" "$root/proc/1925"
    : > "$chroot/root/moonraker-env/moonraker/moonraker.py"
    printf '%s\0' /root/moonraker-env/bin/python3 /root/moonraker-env/moonraker/moonraker.py \
        -d /root/printer_data > "$root/proc/1925/cmdline"
    ln -s "$chroot" "$root/proc/1925/root"
    # A process merely naming the script, as a grep for it would.
    mkdir -p "$root/proc/77"
    printf '%s\0' grep moonraker.py > "$root/proc/77/cmdline"
    export HELIX_PROC_ROOT="$root/proc"
    MOONRAKER_SRC_PATHS="/nonexistent/moonraker"

    run find_moonraker_update_manager_dir
    [ "$status" -eq 0 ]
    [ "$output" = "$chroot/root/moonraker-env/moonraker/components/update_manager" ]

    touch "$chroot/root/moonraker-env/moonraker/components/helix_print.py"
    run find_helix_print_plugin
    [ "$output" = "$chroot/root/moonraker-env/moonraker/components/helix_print.py" ]
}

@test "find_moonraker_update_manager_dir: nothing found echoes empty string" {
    MOONRAKER_SRC_PATHS="/nonexistent/moonraker"
    KLIPPER_HOME="$BATS_TEST_TMPDIR/nonexistent"
    export HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc-empty"
    mkdir -p "$HELIX_PROC_ROOT"

    run find_moonraker_update_manager_dir
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

# =============================================================================
# configure_moonraker_updates: asset_name capability gate (#993)
# =============================================================================

@test "configure_moonraker_updates: supported Moonraker gets the stanza" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" >/dev/null
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "pi"

    grep -q '^\[update_manager helixscreen\]' "$conf"
}

@test "configure_moonraker_updates: unsupported Moonraker does NOT get the stanza" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    mock_command_script "systemctl" 'exit 0'

    # Capture stderr to a file rather than using `run` — remove_update_manager_section
    # shells out via `sh -c`, which breaks bats' run subshell on macOS.
    configure_moonraker_updates "pi" 2>"$BATS_TEST_TMPDIR/gate.log"

    refute_grep '^\[update_manager helixscreen\]' "$conf"
    # And the user is told why, plus what to do instead.
    grep -q 'predates release_info.json asset_name support' "$BATS_TEST_TMPDIR/gate.log"
    grep -q 'v0.10.0' "$BATS_TEST_TMPDIR/gate.log"
    grep -q 'Settings -> Updates' "$BATS_TEST_TMPDIR/gate.log"
    # Unrelated sections are left alone.
    grep -q '^\[update_manager mainsail\]' "$conf"
}

@test "configure_moonraker_updates: net_deploy.py without asset_name is also gated" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_NO_ASSET" >/dev/null
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "pi" 2>"$BATS_TEST_TMPDIR/gate.log"

    refute_grep '^\[update_manager helixscreen\]' "$conf"
}

@test "configure_moonraker_updates: undetermined still writes the stanza, with a warning" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    MOONRAKER_SRC_PATHS="/nonexistent/moonraker"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "pi" 2>"$BATS_TEST_TMPDIR/gate.log"

    # Don't regress installs we can't reason about.
    grep -q '^\[update_manager helixscreen\]' "$conf"
    grep -q 'Could not locate the Moonraker source' "$BATS_TEST_TMPDIR/gate.log"
}

@test "configure_moonraker_updates: unsupported removes a pre-existing stanza" {
    local conf
    conf=$(setup_moonraker_home)
    # Previous install (before this gate existed) already armed the updater.
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    mock_command_script "systemctl" 'exit 0'

    grep -q '^\[update_manager helixscreen\]' "$conf"

    configure_moonraker_updates "pi" 2>"$BATS_TEST_TMPDIR/gate.log"

    # Gun unloaded.
    refute_grep '^\[update_manager helixscreen\]' "$conf"
    refute_grep 'repo: prestonbrown/helixscreen' "$conf"
    grep -q 'Removing the existing' "$BATS_TEST_TMPDIR/gate.log"
    # Everything else survives.
    grep -q '^\[server\]' "$conf"
    grep -q '^\[update_manager mainsail\]' "$conf"
}

# A Creality K2: procd starts Moonraker with -c /usr/share/moonraker/moonraker.conf,
# and printer_data/config under KLIPPER_HOME=/mnt/UDISK holds no moonraker.conf.
# Sets K2_CONF to the conf Moonraker loads.
setup_k2_moonraker() {
    local root="$BATS_TEST_TMPDIR/k2"
    K2_CONF="$root/usr/share/moonraker/moonraker.conf"
    create_moonraker_conf "$K2_CONF"
    mkdir -p "$root/mnt/UDISK/printer_data/config" "$root/proc/28594"
    printf '%s\0' /usr/share/moonraker-env/bin/python /usr/share/moonraker/moonraker.py \
        -c "$K2_CONF" -l "$root/mnt/UDISK/printer_data/logs/moonraker.log" \
        > "$root/proc/28594/cmdline"
    export HELIX_PROC_ROOT="$root/proc"
    KLIPPER_HOME="$root/mnt/UDISK"
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    mock_command_script "systemctl" 'exit 0'
}

@test "configure_moonraker_updates: K2 writes the stanza into the conf Moonraker's -c loads" {
    setup_k2_moonraker
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" package >/dev/null

    configure_moonraker_updates "k2"

    grep -q '^\[update_manager helixscreen\]' "$K2_CONF"
    grep -q '^\[server\]' "$K2_CONF"
}

@test "configure_moonraker_updates: stock K2 Moonraker finds the loaded conf, then the gate warns" {
    setup_k2_moonraker
    # The K2's stock Moonraker: zip_deploy.py with no asset_name, no net_deploy.py.
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" package >/dev/null

    configure_moonraker_updates "k2" >"$BATS_TEST_TMPDIR/gate.log" 2>&1

    grep -qF "Using moonraker.conf at: $K2_CONF" "$BATS_TEST_TMPDIR/gate.log"
    refute_grep 'Could not find moonraker.conf' "$BATS_TEST_TMPDIR/gate.log"
    grep -q 'predates release_info.json asset_name support' "$BATS_TEST_TMPDIR/gate.log"
    refute_grep '^\[update_manager helixscreen\]' "$K2_CONF"
}

@test "configure_moonraker_updates: stock K2 Moonraker unloads a stanza from the conf it loads" {
    setup_k2_moonraker
    create_moonraker_conf_with_helix "$K2_CONF"
    # The K2's stock Moonraker: zip_deploy.py with no asset_name, no net_deploy.py.
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" package >/dev/null

    configure_moonraker_updates "k2" 2>"$BATS_TEST_TMPDIR/gate.log"

    refute_grep '^\[update_manager helixscreen\]' "$K2_CONF"
    grep -q 'predates release_info.json asset_name support' "$BATS_TEST_TMPDIR/gate.log"
    grep -q '^\[server\]' "$K2_CONF"
}

@test "configure_moonraker_updates: unsupported does not migrate an old git_repo stanza" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_git_repo "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "pi" 2>"$BATS_TEST_TMPDIR/gate.log"

    # The gate runs before the migration branch — no type: web section appears.
    refute_grep '^\[update_manager helixscreen\]' "$conf"
}

@test "configure_moonraker_updates: unsupported leaves a conf with no stanza untouched" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    fake_non_buildroot_os_release
    # system_updates_unavailable() is os-release OR no-package-manager, so the
    # package-manager probe has to be pinned too — otherwise a host without apt
    # (macOS, a slim CI container) takes the second term and edits the conf.
    fake_os_package_manager_present
    mock_command_script "systemctl" 'exit 0'

    local before
    before=$(cat "$conf")

    configure_moonraker_updates "pi" 2>/dev/null

    [ "$(cat "$conf")" = "$before" ]
}

@test "configure_moonraker_updates: unsupported still writes the asvc allowlist entry" {
    # The service allowlist is orthogonal to the updater — skipping the stanza
    # must not cost the user the ability to restart HelixScreen from Mainsail.
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    fake_non_buildroot_os_release
    mock_command_script "systemctl" 'exit 0'

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\n" > "$printer_data/moonraker.asvc"

    configure_moonraker_updates "pi" 2>/dev/null

    grep -q '^helixscreen$' "$printer_data/moonraker.asvc"
    refute_grep '^\[update_manager helixscreen\]' "$conf"
}

@test "configure_moonraker_updates: unsupported on buildroot still disables system updates" {
    # The System Update Provider warning is triggered by the mainsail/fluidd
    # update_manager sections, not ours — suppress it either way.
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    fake_buildroot_os_release
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "snapmaker-u1" 2>/dev/null

    refute_grep '^\[update_manager helixscreen\]' "$conf"
    grep -q '^enable_system_updates: False' "$conf"
}

# =============================================================================
# add_update_manager_section
# =============================================================================

@test "add_update_manager_section: appends section to existing conf" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    add_update_manager_section "$conf"

    grep -q '^\[update_manager helixscreen\]' "$conf"
}

@test "add_update_manager_section: creates .bak.helixscreen backup" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    add_update_manager_section "$conf"

    [ -f "${conf}.bak.helixscreen" ]
}

@test "add_update_manager_section: appended section has type: web" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    add_update_manager_section "$conf"

    # Extract the helixscreen section and check type
    awk '/^\[update_manager helixscreen\]/{found=1} found' "$conf" | grep -q "type: web"
}

@test "add_update_manager_section: preserves existing content" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    add_update_manager_section "$conf"

    # Original sections still present
    grep -q '^\[server\]' "$conf"
    grep -q '^\[authorization\]' "$conf"
    grep -q '^\[update_manager mainsail\]' "$conf"
}

# =============================================================================
# update channel in the stanza
# =============================================================================

@test "add_update_manager_section: the stanza names stable whatever the app's channel" {
    # Moonraker's beta lane reads the newest release of every line and offers
    # downgrades, so the stanza never names it (#2147).
    local conf ch
    conf=$(setup_moonraker_home)
    for ch in beta dev; do
        create_moonraker_conf "$conf"
        R2_CHANNEL=$ch
        add_update_manager_section "$conf"
        awk '/^\[update_manager helixscreen\]/{found=1; next} found && /^\[/{exit} found && /^channel:/{print; exit}' \
            "$conf" | grep -qx 'channel: stable' || fail "R2_CHANNEL=$ch wrote another channel"
    done
}

@test "add_update_manager_section: stanza defaults to stable with no R2_CHANNEL" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    unset R2_CHANNEL

    add_update_manager_section "$conf"

    awk '/^\[update_manager helixscreen\]/{found=1; next} found && /^\[/{exit} found && /^channel:/{print; exit}' \
        "$conf" | grep -qx 'channel: stable'
}

@test "sync_update_manager_channel rewrites a beta channel line to stable" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    awk '/^\[update_manager helixscreen\]/{s=1} s && /^channel:/{print "channel: beta"; s=0; next} {print}' \
        "$conf" > "$conf.new" && mv "$conf.new" "$conf"
    R2_CHANNEL=beta

    sync_update_manager_channel "$conf"

    awk '/^\[update_manager helixscreen\]/{found=1; next} found && /^\[/{exit} found && /^channel:/{print; exit}' \
        "$conf" | grep -qx 'channel: stable'
    # The mainsail stanza's channel line is not ours to touch.
    awk '/^\[update_manager mainsail\]/{found=1; next} found && /^\[/{exit} found && /^channel:/{print; exit}' \
        "$conf" | grep -qx 'channel: stable'
}

@test "sync_update_manager_channel is a no-op when the channel already matches" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    unset R2_CHANNEL

    sync_update_manager_channel "$conf"

    refute [ -f "${conf}.bak.helixscreen" ]
    grep -qx 'channel: stable' "$conf"
}

@test "configure_moonraker_updates on beta switches an existing stanza off" {
    local conf restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    restart_moonraker() { touch "$restarted"; }
    R2_CHANNEL=beta

    configure_moonraker_updates "pi"

    refute_grep '^\[update_manager helixscreen\]' "$conf"
    grep -qx '#~ \[update_manager helixscreen\]' "$conf" || fail "no switched-off stanza left"
    grep -qx '#~ channel: stable' "$conf" || fail "the switched-off stanza does not name stable"
    grep -q '^\[update_manager mainsail\]' "$conf" || fail "another stanza went too"
    [ -f "$restarted" ] || fail "Moonraker kept listing HelixScreen"
}

@test "configure_moonraker_updates restarts Moonraker when it rewrites the stanza's channel" {
    local conf restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    awk -v d="$INSTALL_DIR" '/^path:/ { print "path: " d; next } { print }' "$conf" > "$conf.new"
    mv "$conf.new" "$conf"
    restart_moonraker() { touch "$restarted"; }
    R2_CHANNEL=beta

    configure_moonraker_updates "pi"

    [ -f "$restarted" ]
}

@test "configure_moonraker_updates leaves Moonraker running when the stanza already matches" {
    local conf restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    awk -v d="$INSTALL_DIR" '/^path:/ { print "path: " d; next } { print }' "$conf" > "$conf.new"
    mv "$conf.new" "$conf"
    restart_moonraker() { touch "$restarted"; }
    R2_CHANNEL=stable

    configure_moonraker_updates "pi"

    grep -qx 'channel: stable' "$conf"
    [ ! -e "$restarted" ]
}

# A moonraker.conf whose stanza already matches this install, with the
# moonraker.asvc beside it holding @1 (printf format). Sets ASVC.
setup_matching_stanza_with_asvc() {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    awk -v d="$INSTALL_DIR" '/^path:/ { print "path: " d; next } { print }' "$conf" > "$conf.new"
    mv "$conf.new" "$conf"
    R2_CHANNEL=stable
    ASVC="$(dirname "$(dirname "$conf")")/moonraker.asvc"
    printf "$1" > "$ASVC"
}

@test "configure_moonraker_updates restarts Moonraker once when only the allowlist changes" {
    local restarts="$BATS_TEST_TMPDIR/restarts"
    setup_matching_stanza_with_asvc 'klipper\nmoonraker\n'
    restart_moonraker() { echo restart >> "$restarts"; }

    configure_moonraker_updates "pi"

    grep -q '^helixscreen$' "$ASVC"
    [ "$(wc -l < "$restarts")" -eq 1 ]
}

@test "configure_moonraker_updates restarts Moonraker once for a stanza and allowlist change together" {
    local restarts="$BATS_TEST_TMPDIR/restarts"
    setup_matching_stanza_with_asvc 'klipper\nmoonraker\n'
    restart_moonraker() { echo restart >> "$restarts"; }
    R2_CHANNEL=beta

    configure_moonraker_updates "pi"

    [ "$(wc -l < "$restarts")" -eq 1 ]
}

@test "configure_moonraker_updates leaves Moonraker running when the allowlist already has helixscreen" {
    local restarts="$BATS_TEST_TMPDIR/restarts"
    setup_matching_stanza_with_asvc 'klipper\nmoonraker\nhelixscreen\n'
    restart_moonraker() { echo restart >> "$restarts"; }

    configure_moonraker_updates "pi"

    [ "$(grep -c '^helixscreen$' "$ASVC")" -eq 1 ]
    [ ! -e "$restarts" ]
}

@test "configure_moonraker_updates: unsupported restarts Moonraker once when the allowlist changes" {
    local conf restarts="$BATS_TEST_TMPDIR/restarts"
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    fake_non_buildroot_os_release
    printf "klipper\nmoonraker\n" > "$(dirname "$(dirname "$conf")")/moonraker.asvc"
    restart_moonraker() { echo restart >> "$restarts"; }

    configure_moonraker_updates "pi" 2>/dev/null

    [ "$(wc -l < "$restarts")" -eq 1 ]
}

@test "configure_moonraker_updates: unsupported leaves Moonraker running when the allowlist is current" {
    local conf restarts="$BATS_TEST_TMPDIR/restarts"
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    fake_non_buildroot_os_release
    printf "klipper\nhelixscreen\n" > "$(dirname "$(dirname "$conf")")/moonraker.asvc"
    restart_moonraker() { echo restart >> "$restarts"; }

    configure_moonraker_updates "pi" 2>/dev/null

    [ ! -e "$restarts" ]
}

# moonraker.conf that keeps the web UIs' updater stanzas in an included
# mainsail.conf, the HelixScreen one among them. Sets INCLUDED_CONF.
create_moonraker_conf_including_helix() {
    local conf="$1"
    INCLUDED_CONF="$(dirname "$conf")/mainsail.conf"
    printf '[server]\nhost: 0.0.0.0\n\n[include mainsail.conf]\n' > "$conf"
    printf '[update_manager helixscreen]\ntype: web\nchannel: stable\nrepo: prestonbrown/helixscreen\npath: %s\n' \
        "$INSTALL_DIR" > "$INCLUDED_CONF"
}

@test "configure_moonraker_updates on beta switches off a stanza moonraker.conf includes" {
    local conf restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    create_moonraker_conf_including_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    restart_moonraker() { touch "$restarted"; }
    R2_CHANNEL=beta

    configure_moonraker_updates "pi"

    grep -qx '#~ \[update_manager helixscreen\]' "$INCLUDED_CONF" \
        || fail "the included stanza was not switched off where it is"
    # No second stanza, live or off, in the conf itself.
    refute_grep 'update_manager helixscreen' "$conf"
    [ -f "$restarted" ]
}

@test "configure_moonraker_updates finds a stanza through a glob include" {
    local conf conf_dir
    conf=$(setup_moonraker_home)
    conf_dir=$(dirname "$conf")
    mkdir -p "$conf_dir/conf.d"
    printf '[server]\n\n[include conf.d/*.conf]\n' > "$conf"
    printf '[update_manager helixscreen]\ntype: web\nchannel: stable\npath: %s\n' \
        "$INSTALL_DIR" > "$conf_dir/conf.d/helix.conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    restart_moonraker() { :; }
    R2_CHANNEL=beta

    configure_moonraker_updates "pi"

    grep -qx '#~ \[update_manager helixscreen\]' "$conf_dir/conf.d/helix.conf"
    refute_grep 'update_manager helixscreen' "$conf"
}

@test "configure_moonraker_updates: unsupported removes a stanza moonraker.conf includes" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_including_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    mock_command_script "systemctl" 'exit 0'
    restart_moonraker() { :; }

    configure_moonraker_updates "pi"

    refute_grep '^\[update_manager helixscreen\]' "$INCLUDED_CONF"
    grep -q '^\[include mainsail.conf\]' "$conf"
}

# moonraker.conf including a conf under a firmware mod's root, which holds a
# stanza. Sets MOD_CONF.
create_moonraker_conf_including_mod_stanza() {
    local conf="$1"
    HOST_MOD_ROOT="$BATS_TEST_TMPDIR/mod"
    MOD_CONF="$HOST_MOD_ROOT/mod.conf"
    mkdir -p "$HOST_MOD_ROOT"
    printf '[server]\n\n[include %s]\n' "$MOD_CONF" > "$conf"
    printf '[update_manager helixscreen]\ntype: web\nchannel: stable\npath: %s\n' \
        "$INSTALL_DIR" > "$MOD_CONF"
}

@test "configure_moonraker_updates leaves a stanza in the firmware mod's files alone" {
    local conf before
    conf=$(setup_moonraker_home)
    create_moonraker_conf_including_mod_stanza "$conf"
    before=$(cat "$MOD_CONF")
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    restart_moonraker() { :; }
    R2_CHANNEL=beta

    configure_moonraker_updates "pi" 2>"$BATS_TEST_TMPDIR/out.log"

    [ "$(cat "$MOD_CONF")" = "$before" ]
    refute_grep '^\[update_manager helixscreen\]' "$conf"
    grep -q 'which the firmware mod owns - leaving it in place' "$BATS_TEST_TMPDIR/out.log"
}

@test "configure_moonraker_updates: unsupported reports no removal of a mod-owned stanza" {
    local conf before restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    create_moonraker_conf_including_mod_stanza "$conf"
    before=$(cat "$MOD_CONF")
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    mock_command_script "systemctl" 'exit 0'
    restart_moonraker() { touch "$restarted"; }

    configure_moonraker_updates "pi" 2>"$BATS_TEST_TMPDIR/gate.log"

    [ "$(cat "$MOD_CONF")" = "$before" ]
    refute_grep 'Removing the existing' "$BATS_TEST_TMPDIR/gate.log"
    [ ! -e "$restarted" ]
}

# A Z-Mod AD5X layout (see test_moonraker_paths.bats): the mod's conf in its
# git tree, linked into the config dir, including mod_data/user.moonraker.conf.
# Sets ZMOD_TREE, ZMOD_LINK and ZMOD_USER_CONF.
create_zmod_layout() {
    local root="$BATS_TEST_TMPDIR/zmod" conf_dir
    ZMOD_TREE="$root/usr/data/zmod/zmod"
    conf_dir="$root/root/printer_data/config"
    ZMOD_LINK="$conf_dir/moonraker.conf"
    ZMOD_USER_CONF="$conf_dir/mod_data/user.moonraker.conf"
    mkdir -p "$ZMOD_TREE" "$conf_dir/mod_data"
    printf '[server]\nport: 7125\n\n[include mod_data/user.moonraker.conf]\n' > "$ZMOD_TREE/moonraker.conf"
    printf '[authorization]\n' > "$ZMOD_USER_CONF"
    ln -s "$ZMOD_TREE/moonraker.conf" "$ZMOD_LINK"
    HOST_MOD_ROOT=""
    HOST_ZMOD_ROOT="$ZMOD_TREE"
    HOST_MOONRAKER_USER_CONF=""
    KLIPPER_HOME="$root/root"
    export KLIPPER_HOME
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    restart_moonraker() { :; }
}

# The stanza an earlier installer appended to the mod's own conf.
append_stanza_to_zmod_conf() {
    printf '\n[update_manager helixscreen]\ntype: web\nchannel: stable\nrepo: prestonbrown/helixscreen\npath: %s\n' \
        "$INSTALL_DIR" >> "$ZMOD_TREE/moonraker.conf"
}

@test "configure_moonraker_updates: Z-Mod AD5X writes the stanza to the user conf only" {
    create_zmod_layout
    local before
    before=$(cat "$ZMOD_TREE/moonraker.conf")

    configure_moonraker_updates "ad5x"

    [ "$(cat "$ZMOD_TREE/moonraker.conf")" = "$before" ]
    [ ! -e "$ZMOD_TREE/moonraker.conf.bak.helixscreen" ]
    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 1 ]
}

@test "configure_moonraker_updates: Z-Mod upgrade keeps the mod's conf and prints the fix" {
    create_zmod_layout
    append_stanza_to_zmod_conf
    local before
    before=$(cat "$ZMOD_TREE/moonraker.conf")

    configure_moonraker_updates "ad5x" 2>"$BATS_TEST_TMPDIR/out.log"

    [ "$(cat "$ZMOD_TREE/moonraker.conf")" = "$before" ]
    # The updater still works once the mod's file is restored.
    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 1 ]
    grep -q 'which the firmware mod owns - leaving it in place' "$BATS_TEST_TMPDIR/out.log"
    grep -q 'will not update the mod until that file is restored' "$BATS_TEST_TMPDIR/out.log"
    grep -qF "HelixScreen's updater entry is now in $ZMOD_USER_CONF" "$BATS_TEST_TMPDIR/out.log"
    grep -qF "git -C $(host_canonical_path "$ZMOD_TREE") checkout -- moonraker.conf" "$BATS_TEST_TMPDIR/out.log"
    grep -q 'then restart Moonraker' "$BATS_TEST_TMPDIR/out.log"
}

@test "configure_moonraker_updates: Z-Mod upgrade re-run adds no second stanza" {
    create_zmod_layout
    append_stanza_to_zmod_conf

    configure_moonraker_updates "ad5x" 2>/dev/null
    configure_moonraker_updates "ad5x" 2>"$BATS_TEST_TMPDIR/out.log"

    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 1 ]
    # The mod's file is still dirty, so the fix is still printed.
    grep -qF "git -C $(host_canonical_path "$ZMOD_TREE") checkout -- moonraker.conf" "$BATS_TEST_TMPDIR/out.log"
}

# Z-Mod's plugin manager keeps its Moonraker entries in
# mod_data/extra_plugins.moonraker.conf, which the mod's conf includes ahead of
# the user conf. Args: $1 = the helixscreen stanza's path:, empty for none.
# Sets ZMOD_PLUGINS_CONF.
add_zmod_plugin_conf() {
    ZMOD_PLUGINS_CONF="$(dirname "$ZMOD_USER_CONF")/extra_plugins.moonraker.conf"
    printf '[server]\nport: 7125\n\n[include mod_data/extra_plugins.moonraker.conf]\n\n[include mod_data/user.moonraker.conf]\n' \
        > "$ZMOD_TREE/moonraker.conf"
    printf '[update_manager other_plugin]\ntype: web\nchannel: stable\nrepo: someone/other\npath: /srv/other\n' \
        > "$ZMOD_PLUGINS_CONF"
    [ -z "$1" ] || printf '\n[update_manager helixscreen]\ntype: web\nchannel: stable\nrepo: prestonbrown/helixscreen\npath: %s\npersistent_files:\n    config/settings.json\n    config/helixscreen.env\n' \
        "$1" >> "$ZMOD_PLUGINS_CONF"
}

@test "configure_moonraker_updates: Z-Mod plugin manager entry for this install gets no second stanza" {
    create_zmod_layout
    add_zmod_plugin_conf "$INSTALL_DIR"
    local before
    before=$(cat "$ZMOD_PLUGINS_CONF")

    configure_moonraker_updates "ad5x" 2>/dev/null

    # The mod's entry is untouched: path and persistent_files stay as it wrote them.
    [ "$(cat "$ZMOD_PLUGINS_CONF")" = "$before" ]
    [ ! -e "$ZMOD_PLUGINS_CONF.bak.helixscreen" ]
    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 0 ]
}

@test "configure_moonraker_updates: Z-Mod plugin manager entry replaces our earlier stanza" {
    create_zmod_layout
    add_zmod_plugin_conf "$INSTALL_DIR"
    local before restarted="$BATS_TEST_TMPDIR/restarted"
    before=$(cat "$ZMOD_PLUGINS_CONF")
    printf '\n[update_manager helixscreen]\ntype: web\nchannel: stable\nrepo: prestonbrown/helixscreen\npath: %s\n' \
        "$INSTALL_DIR" >> "$ZMOD_USER_CONF"
    restart_moonraker() { : > "$restarted"; }

    configure_moonraker_updates "ad5x" 2>/dev/null

    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 0 ]
    [ "$(cat "$ZMOD_PLUGINS_CONF")" = "$before" ]
    [ -e "$restarted" ]
}

@test "configure_moonraker_updates: Z-Mod plugin manager entry for another path leaves ours in place" {
    create_zmod_layout
    add_zmod_plugin_conf "/srv/elsewhere"
    local before
    before=$(cat "$ZMOD_PLUGINS_CONF")

    configure_moonraker_updates "ad5x" 2>/dev/null

    [ "$(cat "$ZMOD_PLUGINS_CONF")" = "$before" ]
    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 1 ]
    grep -qF "path: $INSTALL_DIR" "$ZMOD_USER_CONF"
}

@test "configure_moonraker_updates: a file the user conf includes keeps its stanza synced, not the mod's" {
    create_zmod_layout
    add_zmod_plugin_conf ""
    local user_inc="$(dirname "$ZMOD_USER_CONF")/helix.conf"
    printf '[update_manager helixscreen]\ntype: web\nchannel: stable\nrepo: prestonbrown/helixscreen\npath: /old/place\n' > "$user_inc"
    printf '[authorization]\n\n[include helix.conf]\n' > "$ZMOD_USER_CONF"

    configure_moonraker_updates "ad5x" 2>/dev/null

    grep -qF "path: $INSTALL_DIR" "$user_inc"
    [ "$(grep -c '^\[update_manager helixscreen\]' "$user_inc" "$ZMOD_USER_CONF" | awk -F: '{n+=$2} END{print n}')" -eq 1 ]
}

@test "configure_moonraker_updates: Z-Mod plugin entry spelled path = is read" {
    create_zmod_layout
    add_zmod_plugin_conf ""
    printf '\n[update_manager helixscreen]\ntype: web\nrepo: prestonbrown/helixscreen\npath = %s\n' "$INSTALL_DIR" >> "$ZMOD_PLUGINS_CONF"

    configure_moonraker_updates "ad5x" 2>/dev/null

    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 0 ]
}

@test "detect_moonraker_integration plans no stanza when the Z-Mod plugin manager lists this install" {
    create_zmod_layout
    add_zmod_plugin_conf "$INSTALL_DIR"

    detect_moonraker_integration ad5x

    [ "${MOONRAKER_ADDS#*update-manager}" = "$MOONRAKER_ADDS" ]
}

@test "configure_moonraker_updates: Z-Mod plugin conf without a helixscreen entry still gets ours" {
    create_zmod_layout
    add_zmod_plugin_conf ""

    configure_moonraker_updates "ad5x" 2>/dev/null

    [ "$(grep -c '^\[update_manager helixscreen\]' "$ZMOD_USER_CONF")" -eq 1 ]
}

@test "remove_update_manager_section removes an included stanza and leaves the mod's" {
    local conf conf_dir before
    conf=$(setup_moonraker_home)
    conf_dir=$(dirname "$conf")
    create_moonraker_conf_including_mod_stanza "$conf"
    printf '[include mainsail.conf]\n' >> "$conf"
    printf '[update_manager helixscreen]\ntype: web\npath: %s\n' "$INSTALL_DIR" > "$conf_dir/mainsail.conf"
    before=$(cat "$MOD_CONF")
    MOONRAKER_CONF_PATHS="$conf"

    remove_update_manager_section

    refute_grep '^\[update_manager helixscreen\]' "$conf_dir/mainsail.conf"
    [ "$(cat "$MOD_CONF")" = "$before" ]
}

@test "configure_moonraker_updates migrates an old stanza in the file moonraker.conf includes" {
    local conf conf_dir
    conf=$(setup_moonraker_home)
    conf_dir=$(dirname "$conf")
    printf '[server]\n\n[include mainsail.conf]\n' > "$conf"
    create_moonraker_conf_with_git_repo "$conf_dir/mainsail.conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    restart_moonraker() { :; }

    configure_moonraker_updates "pi"

    [ "$(grep -c '^\[update_manager helixscreen\]' "$conf_dir/mainsail.conf")" -eq 1 ]
    awk '/^\[update_manager helixscreen\]/{found=1; next} found && /^\[/{exit} found && /^type:/{print; exit}' \
        "$conf_dir/mainsail.conf" | grep -qx 'type: web'
    refute_grep '^\[update_manager helixscreen\]' "$conf"
}

# =============================================================================
# migrate_to_web_type
# =============================================================================

@test "migrate_to_web_type: removes old section and adds web section" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_git_repo "$conf"
    # Override MOONRAKER_CONF_PATHS so find_moonraker_conf finds our test file
    MOONRAKER_CONF_PATHS="$conf"

    migrate_to_web_type "$conf"

    # Old git_repo type should be gone
    local hs_type
    hs_type=$(awk '/^\[update_manager helixscreen\]/{found=1; next} found && /^\[/{exit} found && /^type:/{print; exit}' "$conf")
    refute grep -q 'git_repo' <<<"$hs_type"
    # New web section should exist
    grep -q '^\[update_manager helixscreen\]' "$conf"
    awk '/^\[update_manager helixscreen\]/{found=1; next} found && /^\[/{exit} found && /^type:/{print; exit}' "$conf" | grep -q 'web'
}

@test "migrate_to_web_type: cleans up old -repo directory" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_git_repo "$conf"
    MOONRAKER_CONF_PATHS="$conf"

    # Create old repo directory
    mkdir -p "${INSTALL_DIR}-repo/.git"

    migrate_to_web_type "$conf"

    [ ! -d "${INSTALL_DIR}-repo" ]
}

@test "migrate_to_web_type: no old repo dir does not error" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_git_repo "$conf"
    MOONRAKER_CONF_PATHS="$conf"

    # Ensure no -repo dir exists
    rm -rf "${INSTALL_DIR}-repo"

    # Don't use `run` here — sh -c inside remove_update_manager_section
    # causes fd issues with bats run subshell on macOS
    migrate_to_web_type "$conf"
}

# =============================================================================
# write_release_info
# =============================================================================

@test "write_release_info: an existing file is kept when no binary reports a version" {
    echo '{"version":"v1.0.0"}' > "$INSTALL_DIR/release_info.json"
    rm -f "$INSTALL_DIR/bin/helix-screen"

    run write_release_info
    [ "$status" -eq 0 ]
    # Content unchanged
    grep -q 'v1.0.0' "$INSTALL_DIR/release_info.json"
}

@test "write_release_info: an existing file naming the binary's version is a no-op" {
    printf '{"version":"v1.2.3","asset_name":"keep-me"}' > "$INSTALL_DIR/release_info.json"
    printf '#!/bin/sh\necho "helix-screen v1.2.3"\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"

    run write_release_info
    [ "$status" -eq 0 ]
    grep -q 'keep-me' "$INSTALL_DIR/release_info.json"
}

@test "write_release_info: a stale version is rewritten to the binary's" {
    echo '{"project_name":"helixscreen","version":"v1.1.0-beta.1","asset_name":"helixscreen-k1.zip"}' \
        > "$INSTALL_DIR/release_info.json"
    printf '#!/bin/sh\necho "helix-screen v1.1.0-beta.8"\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    PLATFORM="pi"

    write_release_info

    grep -q '"v1.1.0-beta.8"' "$INSTALL_DIR/release_info.json"
    ! grep -q 'beta.1"' "$INSTALL_DIR/release_info.json"
}

@test "write_release_info: binary not found returns 0" {
    rm -f "$INSTALL_DIR/release_info.json"
    rm -f "$INSTALL_DIR/bin/helix-screen"

    run write_release_info
    [ "$status" -eq 0 ]
    # release_info.json should NOT have been created (no version detected)
    [ ! -f "$INSTALL_DIR/release_info.json" ]
}

@test "write_release_info: creates json when binary reports version" {
    rm -f "$INSTALL_DIR/release_info.json"
    # Create a fake helix-screen binary that reports a version
    cat > "$INSTALL_DIR/bin/helix-screen" << 'BINEOF'
#!/bin/sh
echo "helix-screen v1.2.3-rc1"
BINEOF
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    PLATFORM="pi"

    write_release_info

    [ -f "$INSTALL_DIR/release_info.json" ]
    grep -q '"v1.2.3-rc1"' "$INSTALL_DIR/release_info.json"
    grep -q '"helixscreen-pi.zip"' "$INSTALL_DIR/release_info.json"
}

@test "write_release_info: install dir missing does not crash" {
    rm -rf "$INSTALL_DIR"

    run write_release_info
    [ "$status" -eq 0 ]
}

# =============================================================================
# configure_moonraker_updates
# =============================================================================

@test "configure_moonraker_updates: ad5m platform skips entirely" {
    run configure_moonraker_updates "ad5m"
    [ "$status" -eq 0 ]
}

@test "configure_moonraker_updates: no moonraker.conf found warns but no crash" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/nonexistent"
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"
    # Ensure no binary so write_release_info is a no-op
    rm -f "$INSTALL_DIR/bin/helix-screen"

    run configure_moonraker_updates "pi"
    [ "$status" -eq 0 ]
}

@test "configure_moonraker_updates: section already exists removes persistent_files" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"

    # Fixture has persistent_files — the update path should remove them
    grep -q 'persistent_files:' "$conf"

    configure_moonraker_updates "pi"

    # persistent_files should have been removed (config now lives outside managed path)
    refute grep -q 'persistent_files:' "$conf"
    refute grep -q 'config/settings.json' "$conf"
    # Section header still present
    grep -q '^\[update_manager helixscreen\]' "$conf"
}

@test "configure_moonraker_updates: old git_repo section triggers migration" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_git_repo "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"

    # Mock systemctl so restart_moonraker doesn't fail
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "pi"

    # Should now have web type, not git_repo
    awk '/^\[update_manager helixscreen\]/{found=1; next} found && /^\[/{exit} found && /^type:/{print; exit}' "$conf" | grep -q 'web'
}

# =============================================================================
# restart_moonraker: the shared HTTP restart (moonraker_restart)
# =============================================================================

# A Klipper home whose moonraker.conf serves on port $1, no Moonraker process
# visible, Moonraker's HTTP API (mock_moonraker_http: state and request log
# under $BATS_TEST_TMPDIR/mr), and a systemctl, sudo and service that log any
# call to $BATS_TEST_TMPDIR/service.log.
stage_moonraker_on_port() {
    export KLIPPER_HOME="$BATS_TEST_TMPDIR/home"
    mkdir -p "$KLIPPER_HOME/printer_data/config" "$BATS_TEST_TMPDIR/proc"
    printf '[server]\nhost: 0.0.0.0\nport: %s\n' "$1" > "$KLIPPER_HOME/printer_data/config/moonraker.conf"
    export HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc"
    unset MOONRAKER_URL
    local cmd
    for cmd in systemctl sudo service; do
        mock_command_script "$cmd" "printf '%s %s\\n' $cmd \"\$*\" >> '$BATS_TEST_TMPDIR/service.log'; exit 1"
    done
    mock_moonraker_http "$BATS_TEST_TMPDIR/mr"
    eval "$REAL_RESTART_MOONRAKER"
}

@test "installer_moonraker_url: loopback on the port moonraker.conf names" {
    stage_moonraker_on_port 80
    [ "$(installer_moonraker_url)" = "http://127.0.0.1:80" ]
    MOONRAKER_URL=http://10.0.0.9:7125
    [ "$(installer_moonraker_url)" = "http://10.0.0.9:7125" ]
}

@test "restart_moonraker: asks Moonraker over HTTP to restart in place, on its own port, and runs no service manager" {
    stage_moonraker_on_port 80
    SUDO=sudo

    run restart_moonraker

    [ "$status" -eq 0 ]
    grep -qx 'POST http://127.0.0.1:80/server/restart' "$BATS_TEST_TMPDIR/mr/log" ||
        fail "no in-place restart on port 80: $(cat "$BATS_TEST_TMPDIR/mr/log")"
    [ ! -e "$BATS_TEST_TMPDIR/service.log" ] || fail "ran a service manager: $(cat "$BATS_TEST_TMPDIR/service.log")"
    contains "Asked Moonraker to restart itself" "$output"
    contains "Moonraker is ready" "$output"
}

@test "restart_moonraker: a Moonraker that is not running is reported, and nothing else is touched" {
    stage_moonraker_on_port 7125
    rm -f "$BATS_TEST_TMPDIR/mr/up"

    run restart_moonraker

    [ "$status" -eq 0 ] || fail "aborted the install"
    [ "$(cat "$BATS_TEST_TMPDIR/mr/log")" = "GET http://127.0.0.1:7125/server/info" ] ||
        fail "asked more than whether Moonraker answers: $(cat "$BATS_TEST_TMPDIR/mr/log")"
    [ ! -e "$BATS_TEST_TMPDIR/service.log" ] || fail "ran a service manager: $(cat "$BATS_TEST_TMPDIR/service.log")"
    contains "Moonraker is not running; start it and the change takes effect" "$output"
}

@test "restart_moonraker: with a print printing or paused, Moonraker is not asked to restart" {
    local state
    for state in printing paused; do
        stage_moonraker_on_port 7125
        : > "$BATS_TEST_TMPDIR/mr/log"
        printf '%s' "$state" > "$BATS_TEST_TMPDIR/mr/print_state"

        run restart_moonraker

        [ "$status" -eq 0 ] || fail "$state: aborted the install"
        grep -q 'print_stats' "$BATS_TEST_TMPDIR/mr/log" || fail "$state: never asked for the print state"
        if grep -q '^POST' "$BATS_TEST_TMPDIR/mr/log"; then fail "$state: restarted Moonraker mid-print"; fi
        contains "needs a restart after the print" "$output"
    done
}

@test "moonraker_request: a curl impostor is never run, wget is used" {
    # A K1's /usr/bin/curl is libhv's example client: it rejects -s and -f.
    local curl_log="$BATS_TEST_TMPDIR/curl.log" log="$BATS_TEST_TMPDIR/wget.log"
    mock_command_script "curl" "printf '%s\\n' \"\$*\" >> '$curl_log'; case \"\$1\" in --version) echo 'curl version 1.0.0';; esac; exit 0"
    mock_command_script "wget" "printf '%s\\n' \"\$*\" >> '$log'; exit 0"

    moonraker_request POST http://127.0.0.1:7125/server/restart 5

    [ "$HTTP_STATUS" = 200 ]
    grep -q -- "--post-data= http://127.0.0.1:7125/server/restart" "$log"
    ! grep -q "server/restart" "$curl_log"
}

@test "moonraker_request: wget's error message gives the status, so a 401 answers and a refused connection does not" {
    mock_command_script "curl" 'exit 127'
    local msg
    for msg in "wget: server returned error: HTTP/1.1 401 Unauthorized" \
        "HTTP request sent, awaiting response... 401 Unauthorized" "ERROR 401: Unauthorized."; do
        mock_command_script "wget" "echo '$msg' >&2; exit 1"
        _REAL_CURL=""
        moonraker_request GET http://127.0.0.1:7125/server/info 2 && fail "a 401 is not a success"
        [ "$HTTP_STATUS" = 401 ] || fail "'$msg' read as '$HTTP_STATUS'"
        moonraker_request POST http://127.0.0.1:7125/server/restart 5 && fail "a 401 is not a success"
        [ "$HTTP_STATUS" = 401 ] || fail "POST: '$msg' read as '$HTTP_STATUS'"
    done
    mock_command_script "wget" "echo 'wget: unable to connect to remote host (127.0.0.1): Connection refused' >&2; exit 1"
    moonraker_request GET http://127.0.0.1:7125/server/info 2 && fail "nothing answered"
    [ -z "$HTTP_STATUS" ]
}

@test "moonraker_request: GNU wget tries once, and reads its status in the C locale whatever the host's" {
    local log="$BATS_TEST_TMPDIR/wget.log"
    mock_command_script "curl" 'exit 127'
    # A German GNU wget words its status line its own way unless LC_ALL=C.
    mock_command_script "wget" "case \"\$1\" in --version) echo 'GNU Wget 1.21.4 built on linux-gnu.'; exit 0;; esac
printf '%s|%s\\n' \"\${LC_ALL:-}\" \"\$*\" >> '$log'
if [ \"\${LC_ALL:-}\" = C ]; then echo 'HTTP request sent, awaiting response... 401 Unauthorized' >&2
else echo 'HTTP-Anforderung gesendet, auf Antwort wird gewartet ... 401 Unauthorized' >&2; fi
exit 1"
    _REAL_CURL=""

    LC_ALL=de_DE.UTF-8 LANG=de_DE.UTF-8 moonraker_request POST http://127.0.0.1:7125/server/restart 5 && fail "a 401 is not a success"
    [ "$HTTP_STATUS" = 401 ] || fail "POST read as '$HTTP_STATUS': $(cat "$log")"
    [ "$(grep -c . "$log")" -eq 1 ] || fail "POST ran wget more than once: $(cat "$log")"
    : > "$log"
    LC_ALL=de_DE.UTF-8 LANG=de_DE.UTF-8 moonraker_request GET http://127.0.0.1:7125/server/info 2 && fail "a 401 is not a success"
    [ "$HTTP_STATUS" = 401 ] || fail "GET read as '$HTTP_STATUS': $(cat "$log")"
    while IFS='|' read -r locale args; do
        [ "$locale" = C ] || fail "wget ran in locale '$locale'"
        case " $args " in *" --tries=1 "*) ;; *) fail "GNU wget may retry: $args" ;; esac
    done < "$log"
}

@test "moonraker_request: a wget GET that used its whole timeout is not run again for a status" {
    local log="$BATS_TEST_TMPDIR/wget.log"
    mock_command_script "curl" 'exit 127'
    mock_fake_clock
    # Each run stands in for one that waited its full -T and heard nothing.
    mock_command_script "wget" "[ \"\$1\" != --version ] || exit 1; echo x >> '$log'; echo \$((\$(cat '$BATS_TEST_TMPDIR/clock') + 5)) > '$BATS_TEST_TMPDIR/clock'; exit 4"
    _REAL_CURL=""

    moonraker_request GET http://127.0.0.1:7125/server/info 5 && fail "nothing answered"
    [ -z "$HTTP_STATUS" ] || fail "status '$HTTP_STATUS'"
    [ "$(grep -c . "$log")" -eq 1 ] || fail "ran wget $(grep -c . "$log") times"
}

@test "moonraker_request: BusyBox wget, which may reject --tries, is never given it" {
    local log="$BATS_TEST_TMPDIR/wget.log"
    mock_command_script "curl" 'exit 127'
    mock_command_script "wget" "for a; do case \"\$a\" in --version | --tries* | -t) echo \"wget: unrecognized option '\$a'\" >&2; exit 1;; esac; done
printf '%s\\n' \"\$*\" >> '$log'
case \"\$*\" in *-O\\ -*) printf '{\"result\":{}}';; esac
exit 0"
    _REAL_CURL=""

    moonraker_request POST http://127.0.0.1:7125/server/restart 5 || fail "POST: '$HTTP_STATUS'"
    moonraker_request GET http://127.0.0.1:7125/server/info 2 || fail "GET: '$HTTP_STATUS'"
    [ "$HTTP_BODY" = '{"result":{}}' ] || fail "body '$HTTP_BODY'"
    [ "$(grep -c . "$log")" -eq 2 ] || fail "$(cat "$log")"
}

# =============================================================================
# remove_update_manager_section (edge cases)
# =============================================================================

@test "remove_update_manager_section: conf does not exist returns 0" {
    KLIPPER_HOME="$BATS_TEST_TMPDIR/nonexistent"
    MOONRAKER_CONF_PATHS="/nonexistent/moonraker.conf"

    run remove_update_manager_section
    [ "$status" -eq 0 ]
}

@test "remove_update_manager_section: section at end of file is cleanly removed" {
    local conf
    conf=$(setup_moonraker_home)
    # Create conf with helixscreen section at the very end (no following section)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"

    remove_update_manager_section

    # helixscreen section should be gone
    refute grep -q '^\[update_manager helixscreen\]' "$conf"
    # Other sections still present
    grep -q '^\[server\]' "$conf"
    grep -q '^\[update_manager mainsail\]' "$conf"
}

@test "remove_update_manager_section: an awk cut short by a full disk leaves moonraker.conf whole" {
    local conf real
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    cp "$conf" "$BATS_TEST_TMPDIR/conf.before"
    # BusyBox awk exits 0 when its write to a full disk fails; output into a
    # pipe comes through whole.
    real=$(command -v awk)
    mock_command_script "awk" "case \"\$*\" in *'update_manager helixscreen'*)
    if [ -f /dev/stdout ]; then $real \"\$@\" | head -c 30; exit 0; fi ;; esac
exec $real \"\$@\""

    remove_update_manager_section 2>/dev/null || true

    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$conf" || fail "moonraker.conf replaced: $(cat "$conf")"
    [ -z "$(find "$(dirname "$conf")" -name 'moonraker.conf.helixtmp*')" ] || fail "staging file left"
}

@test "migrate_to_web_type: a failed removal adds no second helixscreen section" {
    local conf real
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    real=$(command -v awk)
    mock_command_script "awk" "case \"\$*\" in *'update_manager helixscreen'*)
    if [ -f /dev/stdout ]; then $real \"\$@\" | head -c 30; exit 0; fi ;; esac
exec $real \"\$@\""

    run migrate_to_web_type "$conf"

    [ "$status" -eq 1 ]
    [ "$(grep -c '^\[update_manager helixscreen\]' "$conf")" -eq 1 ] || fail "sections: $(cat "$conf")"
}

@test "remove_update_manager_section: only helixscreen removed, others preserved" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    # Add helixscreen section between other sections
    cat >> "$conf" << 'CONF'

# HelixScreen Update Manager
# Added by HelixScreen installer - enables one-click updates from Mainsail/Fluidd
[update_manager helixscreen]
type: zip
channel: stable
repo: prestonbrown/helixscreen
path: /opt/helixscreen
managed_services: helixscreen

[update_manager klipper]
type: git_repo
channel: dev
path: ~/klipper
CONF
    MOONRAKER_CONF_PATHS="$conf"

    remove_update_manager_section

    # helixscreen section should be gone
    refute grep -q '^\[update_manager helixscreen\]' "$conf"
    # All other sections intact
    grep -q '^\[server\]' "$conf"
    grep -q '^\[authorization\]' "$conf"
    grep -q '^\[update_manager mainsail\]' "$conf"
    grep -q '^\[update_manager klipper\]' "$conf"
    # Comment lines also removed
    refute grep -q '# HelixScreen Update Manager' "$conf"
    ! grep -q '# Added by HelixScreen installer' "$conf"
}

# The removal used to delete two comment lines by literal pattern while the
# generator wrote five, so every install/uninstall cycle orphaned the other
# three. Verified on a CC1: after install, uninstall, install, the
# mainsail#2444 line appeared twice in moonraker.conf.
@test "remove_update_manager_section: removes the whole generated comment block" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"

    add_update_manager_section "$conf"
    remove_update_manager_section

    # Every line the generator emits must be gone, not just the two that
    # were named explicitly.
    refute grep -q 'HelixScreen Update Manager' "$conf"
    refute grep -q 'Added by HelixScreen installer' "$conf"
    refute grep -q 'type: web is used instead of type: zip' "$conf"
    refute grep -q 'mainsail#2444' "$conf"
    refute grep -q 'A systemd path unit handles service restart' "$conf"
}

# The real-world symptom: residue accumulates across cycles.
@test "remove_update_manager_section: add/remove round-trip restores the file exactly" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"

    cp "$conf" "$BATS_TEST_TMPDIR/original.conf"

    # Three full cycles: any per-cycle residue compounds and shows up here.
    add_update_manager_section "$conf"
    remove_update_manager_section
    add_update_manager_section "$conf"
    remove_update_manager_section
    add_update_manager_section "$conf"
    remove_update_manager_section

    diff -u "$BATS_TEST_TMPDIR/original.conf" "$conf"
}

@test "remove_update_manager_section: leaves an unrelated preceding comment alone" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"

    printf '\n# operator note: do not delete this\n' >> "$conf"
    add_update_manager_section "$conf"
    remove_update_manager_section

    grep -q '# operator note: do not delete this' "$conf"
    refute grep -q '^\[update_manager helixscreen\]' "$conf"
}

# =============================================================================
# ensure_moonraker_asvc
# =============================================================================

@test "ensure_moonraker_asvc: adds helixscreen to existing asvc file" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    # Create moonraker.asvc in printer_data (two levels up from config/moonraker.conf)
    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\n" > "$printer_data/moonraker.asvc"

    ensure_moonraker_asvc "$conf"

    grep -q '^helixscreen$' "$printer_data/moonraker.asvc"
}

@test "ensure_moonraker_asvc: skips if helixscreen already present" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\nhelixscreen\n" > "$printer_data/moonraker.asvc"

    local before
    before=$(cat "$printer_data/moonraker.asvc")

    ensure_moonraker_asvc "$conf"

    # Content should be unchanged — no duplicate entry
    [ "$(cat "$printer_data/moonraker.asvc")" = "$before" ]
}

@test "ensure_moonraker_asvc: no asvc file returns 0" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    rm -f "$printer_data/moonraker.asvc"

    run ensure_moonraker_asvc "$conf"
    [ "$status" -eq 0 ]
}

@test "ensure_moonraker_asvc: does not match partial names" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\nhelixscreen-old\n" > "$printer_data/moonraker.asvc"

    ensure_moonraker_asvc "$conf"

    # Should have added helixscreen (helixscreen-old is not an exact match)
    grep -q '^helixscreen$' "$printer_data/moonraker.asvc"
    # Original entry still there
    grep -q '^helixscreen-old$' "$printer_data/moonraker.asvc"
}

# =============================================================================
# remove_moonraker_asvc
#
# ensure_moonraker_asvc had no removal counterpart, so uninstall left
# helixscreen in the allowlist forever (observed on a CC1 running COSMOS).
# =============================================================================

@test "remove_moonraker_asvc: removes the helixscreen entry" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\nhelixscreen\n" > "$printer_data/moonraker.asvc"

    remove_moonraker_asvc "$conf"

    refute grep -q '^helixscreen$' "$printer_data/moonraker.asvc"
    # Everything else survives
    grep -q '^klipper$' "$printer_data/moonraker.asvc"
    grep -q '^moonraker$' "$printer_data/moonraker.asvc"
}

@test "remove_moonraker_asvc: add/remove round-trip restores the file exactly" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\nKlipperScreen\n" > "$printer_data/moonraker.asvc"
    cp "$printer_data/moonraker.asvc" "$BATS_TEST_TMPDIR/original.asvc"

    ensure_moonraker_asvc "$conf"
    remove_moonraker_asvc "$conf"

    diff -u "$BATS_TEST_TMPDIR/original.asvc" "$printer_data/moonraker.asvc"
}

@test "remove_moonraker_asvc: does not touch partial-name entries" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nhelixscreen-old\nhelixscreen\n" > "$printer_data/moonraker.asvc"

    remove_moonraker_asvc "$conf"

    refute grep -q '^helixscreen$' "$printer_data/moonraker.asvc"
    grep -q '^helixscreen-old$' "$printer_data/moonraker.asvc"
}

@test "remove_moonraker_asvc: no asvc file returns 0" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    run remove_moonraker_asvc "$conf"
    [ "$status" -eq 0 ]
}

@test "remove_moonraker_asvc: entry absent is a no-op returning 0" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\n" > "$printer_data/moonraker.asvc"
    cp "$printer_data/moonraker.asvc" "$BATS_TEST_TMPDIR/original.asvc"

    run remove_moonraker_asvc "$conf"
    [ "$status" -eq 0 ]
    diff -u "$BATS_TEST_TMPDIR/original.asvc" "$printer_data/moonraker.asvc"
}

# =============================================================================
# configure_moonraker_updates + asvc integration
# =============================================================================

@test "configure_moonraker_updates: adds helixscreen to asvc when adding section" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\n" > "$printer_data/moonraker.asvc"

    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "pi"

    grep -q '^helixscreen$' "$printer_data/moonraker.asvc"
}

@test "configure_moonraker_updates: adds to asvc even when section already exists" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"

    local printer_data
    printer_data="$(dirname "$(dirname "$conf")")"
    printf "klipper\nmoonraker\n" > "$printer_data/moonraker.asvc"

    configure_moonraker_updates "pi"

    grep -q '^helixscreen$' "$printer_data/moonraker.asvc"
}

# =============================================================================
# cleanup_unsupported_options
# =============================================================================

@test "cleanup_unsupported_options: removes persistent_files from section that has it" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    # Add helixscreen section WITH persistent_files (simulates old install)
    cat >> "$conf" << 'CONF'

[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: /opt/helixscreen
persistent_files:
    config/settings.json
    config/helixscreen.env

[update_manager klipper]
type: git_repo
CONF

    cleanup_unsupported_options "$conf"

    # persistent_files should have been removed
    local hs_section
    hs_section=$(awk '/^\[update_manager helixscreen\]/{found=1} found && /^\[update_manager klipper\]/{exit} found' "$conf")
    refute grep -q 'persistent_files:' <<<"$hs_section"
    refute grep -q 'config/settings.json' <<<"$hs_section"
    refute grep -q 'config/helixscreen.env' <<<"$hs_section"
}

@test "cleanup_unsupported_options: no-op when persistent_files already absent" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    # Add helixscreen section WITHOUT persistent_files (already clean)
    cat >> "$conf" << 'CONF'

[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: /opt/helixscreen
CONF

    local before
    before=$(cat "$conf")

    cleanup_unsupported_options "$conf"

    # Content should be unchanged — nothing to remove
    [ "$(cat "$conf")" = "$before" ]
}

@test "cleanup_unsupported_options: preserves other sections when removing" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    cat >> "$conf" << 'CONF'

[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: /usr/data/helixscreen
persistent_files:
    config/settings.json
    config/.disabled_services

[update_manager klipper]
type: git_repo
channel: dev
path: ~/klipper
CONF

    cleanup_unsupported_options "$conf"

    # persistent_files removed
    refute grep -q 'persistent_files:' "$conf"
    # Other sections preserved
    grep -q '^\[server\]' "$conf"
    grep -q '^\[authorization\]' "$conf"
    grep -q '^\[update_manager mainsail\]' "$conf"
    grep -q '^\[update_manager klipper\]' "$conf"
    grep -q 'path: ~/klipper' "$conf"
}

@test "cleanup_unsupported_options: removes persistent_files between other config lines" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    cat >> "$conf" << 'CONF'

[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: /usr/data/helixscreen
persistent_files:
    config/settings.json
    config/.disabled_services
CONF

    cleanup_unsupported_options "$conf"

    # persistent_files and its continuation lines should be gone
    refute grep -q 'persistent_files:' "$conf"
    refute grep -q 'config/settings.json' "$conf"
    # path: line should still be present
    grep -q 'path: /usr/data/helixscreen' "$conf"
    # type: line should still be present
    grep -q 'type: web' "$conf"
}

# =============================================================================
# disable_system_updates_on_buildroot
# =============================================================================

# Helper: make is_buildroot_distro() return true by pointing OS_RELEASE_FILE
# at a fixture os-release that contains "buildroot".
fake_buildroot_os_release() {
    local osr="$BATS_TEST_TMPDIR/etc/os-release"
    mkdir -p "$(dirname "$osr")"
    cat > "$osr" << 'OSR'
NAME=Buildroot
VERSION=2021.02
ID=buildroot
OSR
    export OS_RELEASE_FILE="$osr"
}

# Helper: make is_buildroot_distro() return false (non-buildroot distro).
fake_non_buildroot_os_release() {
    local osr="$BATS_TEST_TMPDIR/etc/os-release"
    mkdir -p "$(dirname "$osr")"
    cat > "$osr" << 'OSR'
NAME="Debian GNU/Linux"
VERSION="12 (bookworm)"
ID=debian
OSR
    export OS_RELEASE_FILE="$osr"
}

# Helper: os-release with an arbitrary ID that is neither buildroot nor debian.
# COSMOS (CC1) has no os-release at all; the K2 Plus reports ID="openwrt".
fake_os_release_with_id() {
    local osr="$BATS_TEST_TMPDIR/etc/os-release"
    mkdir -p "$(dirname "$osr")"
    printf 'ID="%s"\n' "$1" > "$osr"
    export OS_RELEASE_FILE="$osr"
}

# Helper: no /etc/os-release on disk at all. This is the real CC1/COSMOS
# (Yocto/poky) shape — the file is absent, so any grep-based distro probe
# fails on the [ -f ] test before it ever looks at the contents.
fake_absent_os_release() {
    export OS_RELEASE_FILE="$BATS_TEST_TMPDIR/etc/os-release-does-not-exist"
    rm -f "$OS_RELEASE_FILE"
}

# Helper: firmware with no OS package manager (CC1, K1, K2, U1 — none have apt).
fake_no_os_package_manager() {
    export OS_PACKAGE_MANAGER_CMDS="helix-no-such-package-manager"
}

# Helper: a distro that does have a working package manager (Pi/Debian/Armbian).
# Pinned explicitly rather than relying on the machine running the suite having
# apt — CI containers may not, and that would silently flip these tests.
fake_os_package_manager_present() {
    export OS_PACKAGE_MANAGER_CMDS="sh"
}

@test "disable_system_updates_on_buildroot: adds bare section + key on buildroot" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_buildroot_os_release

    disable_system_updates_on_buildroot "$conf"

    # A bare [update_manager] section now exists (exact match, no name)
    grep -qE '^\[update_manager\][[:space:]]*$' "$conf"
    # enable_system_updates: False is present under it
    awk '
        /^\[update_manager\][[:space:]]*$/ { in_section=1; next }
        in_section && /^\[/ { in_section=0 }
        in_section && /enable_system_updates:[[:space:]]*False/ { found=1 }
        END { exit (found ? 0 : 1) }
    ' "$conf"
    # The helixscreen section is still intact
    grep -q '^\[update_manager helixscreen\]' "$conf"
    # Backup was created
    [ -f "${conf}.bak.helixscreen" ]
}

@test "disable_system_updates_on_buildroot: idempotent — no duplicate section or key" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_buildroot_os_release

    disable_system_updates_on_buildroot "$conf"
    disable_system_updates_on_buildroot "$conf"

    # Exactly one bare [update_manager] section
    [ "$(grep -cE '^\[update_manager\][[:space:]]*$' "$conf")" -eq 1 ]
    # Exactly one enable_system_updates key
    [ "$(grep -cE '^[[:space:]]*enable_system_updates:' "$conf")" -eq 1 ]
}

@test "disable_system_updates_on_buildroot: merges key into existing bare section" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    # Pre-existing bare [update_manager] with another key (common on K1/K2)
    cat >> "$conf" << 'CONF'

[update_manager]
channel: dev
CONF
    fake_buildroot_os_release

    disable_system_updates_on_buildroot "$conf"

    # Still exactly one bare section (merged, not duplicated)
    [ "$(grep -cE '^\[update_manager\][[:space:]]*$' "$conf")" -eq 1 ]
    # The original key is preserved
    grep -q '^channel: dev' "$conf"
    # The new key was added under the bare section
    awk '
        /^\[update_manager\][[:space:]]*$/ { in_section=1; next }
        in_section && /^\[/ { in_section=0 }
        in_section && /enable_system_updates:[[:space:]]*False/ { found=1 }
        END { exit (found ? 0 : 1) }
    ' "$conf"
}

@test "disable_system_updates_on_buildroot: respects existing user value" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    # User already set it to True — we must not override
    cat >> "$conf" << 'CONF'

[update_manager]
enable_system_updates: True
CONF
    fake_buildroot_os_release

    disable_system_updates_on_buildroot "$conf"

    # User's True value is untouched
    grep -q '^enable_system_updates: True' "$conf"
    refute grep -q '^enable_system_updates: False' "$conf"
    # No backup needed (early return, no edit)
    [ ! -f "${conf}.bak.helixscreen" ]
}

@test "disable_system_updates_on_buildroot: appends bare section when no helixscreen block" {
    local conf
    conf=$(setup_moonraker_home)
    # Plain conf, no helixscreen section at all
    create_moonraker_conf "$conf"
    fake_buildroot_os_release

    disable_system_updates_on_buildroot "$conf"

    grep -qE '^\[update_manager\][[:space:]]*$' "$conf"
    grep -q '^enable_system_updates: False' "$conf"
}

@test "disable_system_updates_on_buildroot: non-buildroot is a no-op" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_non_buildroot_os_release
    # Not buildroot is only half the predicate: system_updates_unavailable()
    # also fires when no package manager is on PATH, so pin that too rather
    # than inheriting whatever the host running the suite happens to have.
    fake_os_package_manager_present

    local before
    before=$(cat "$conf")

    disable_system_updates_on_buildroot "$conf"

    # Nothing added, nothing changed
    [ "$(cat "$conf")" = "$before" ]
    refute grep -qE '^\[update_manager\][[:space:]]*$' "$conf"
    refute grep -q 'enable_system_updates' "$conf"
    [ ! -f "${conf}.bak.helixscreen" ]
}

@test "disable_system_updates_on_buildroot: missing conf does not crash" {
    fake_buildroot_os_release
    run disable_system_updates_on_buildroot "/nonexistent/moonraker.conf"
    [ "$status" -eq 0 ]
}

# -----------------------------------------------------------------------------
# Firmware with no OS package manager, but not identifying as buildroot.
#
# Moonraker's PackageDeploy tries PackageKit over DBus, then falls back to the
# apt CLI and nothing else (system_deploy.py _get_fallback_provider: "Currently
# only the API Fallback provider is available"). With neither, it emits four
# permanent warnings into Mainsail/Fluidd: three "Unable to find DBus PolKit
# Interface" plus "Unable to initialize System Update Provider for
# distribution". Verified on a live CC1.
#
# The buildroot string check misses two shipped platforms:
#   CC1  (COSMOS/Yocto) — no /etc/os-release at all
#   K2+  (OpenWrt)      — ID="openwrt"
# -----------------------------------------------------------------------------

@test "disable_system_updates: fires when os-release is absent (CC1/COSMOS)" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_absent_os_release
    fake_no_os_package_manager

    disable_system_updates_on_buildroot "$conf"

    grep -qE '^\[update_manager\][[:space:]]*$' "$conf"
    grep -q '^enable_system_updates: False' "$conf"
    # Our one-click updater section must survive untouched
    grep -q '^\[update_manager helixscreen\]' "$conf"
}

@test "disable_system_updates: fires on OpenWrt with no package manager (K2 Plus)" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_os_release_with_id "openwrt"
    fake_no_os_package_manager

    disable_system_updates_on_buildroot "$conf"

    grep -qE '^\[update_manager\][[:space:]]*$' "$conf"
    grep -q '^enable_system_updates: False' "$conf"
}

@test "disable_system_updates: fires on Yocto/poky with no package manager" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_os_release_with_id "poky"
    fake_no_os_package_manager

    disable_system_updates_on_buildroot "$conf"

    grep -q '^enable_system_updates: False' "$conf"
}

@test "disable_system_updates: no-op on Debian where apt actually works" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_non_buildroot_os_release
    fake_os_package_manager_present

    local before
    before=$(cat "$conf")

    disable_system_updates_on_buildroot "$conf"

    # OS updates work on a Pi/Debian host — leave them enabled
    [ "$(cat "$conf")" = "$before" ]
    refute grep -q 'enable_system_updates' "$conf"
    [ ! -f "${conf}.bak.helixscreen" ]
}

@test "disable_system_updates: still fires on buildroot even if apt exists" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_helix "$conf"
    fake_buildroot_os_release
    fake_os_package_manager_present

    disable_system_updates_on_buildroot "$conf"

    # Preserves the pre-existing buildroot behaviour regardless of the new probe
    grep -q '^enable_system_updates: False' "$conf"
}

@test "configure_moonraker_updates: buildroot adds enable_system_updates: False" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_buildroot_os_release
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "k1"

    # Our helixscreen section was added
    grep -q '^\[update_manager helixscreen\]' "$conf"
    # And the buildroot warning suppression key is present
    grep -qE '^\[update_manager\][[:space:]]*$' "$conf"
    grep -q '^enable_system_updates: False' "$conf"
}

@test "configure_moonraker_updates: non-buildroot does NOT add enable_system_updates" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_non_buildroot_os_release
    # The no-package-manager term of system_updates_unavailable() would fire on
    # its own on a host without apt, so pin the probe as well as the os-release.
    fake_os_package_manager_present
    mock_command_script "systemctl" 'exit 0'

    configure_moonraker_updates "pi"

    grep -q '^\[update_manager helixscreen\]' "$conf"
    refute grep -qE '^\[update_manager\][[:space:]]*$' "$conf"
    ! grep -q 'enable_system_updates' "$conf"
}

@test "configure_moonraker_updates: existing section without persistent_files is a no-op" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    # Add section WITHOUT persistent_files (already clean — nothing to remove)
    # path: has to name INSTALL_DIR, or the drift rewrite fires and this stops
    # being a no-op for a reason that has nothing to do with persistent_files.
    cat >> "$conf" << CONF

[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: ${INSTALL_DIR}
CONF
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    # "Unchanged" only holds where system_updates_unavailable() is false, which
    # needs BOTH a non-buildroot os-release and a package manager on PATH. Left
    # to the ambient host this passes on Debian CI and fails anywhere without apt.
    fake_non_buildroot_os_release
    fake_os_package_manager_present

    local original_content
    original_content=$(cat "$conf")

    configure_moonraker_updates "k1"

    # No persistent_files to remove, so content should be unchanged
    [ "$(cat "$conf")" = "$original_content" ]
}

# =============================================================================
# open_plugin_to_moonraker
# =============================================================================

mode_of() { stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1"; }

# INSTALL_DIR under a 0700 parent the installer did not make, everything in it
# as umask 077 leaves it, and a Moonraker running with uid $1.
stage_private_install() {
    local uid="$1"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/userdata/helixscreen"
    local plugin="$INSTALL_DIR/moonraker-plugin"
    mkdir -p "$plugin/tests" "$INSTALL_DIR/config"
    : > "$plugin/helix_print.py"
    : > "$plugin/tests/test_x.py"
    printf '#!/bin/sh\n' > "$plugin/install.sh"
    : > "$INSTALL_DIR/config/settings.json"
    chmod 0600 "$plugin/helix_print.py" "$plugin/tests/test_x.py" "$INSTALL_DIR/config/settings.json"
    chmod 0700 "$plugin/install.sh" "$plugin/tests" "$plugin" "$INSTALL_DIR/config" "$INSTALL_DIR" \
        "$BATS_TEST_TMPDIR/userdata"
    export HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc"
    mkdir -p "$HELIX_PROC_ROOT/700"
    printf '%s\0' python3 /home/lava/moonraker/moonraker/moonraker.py > "$HELIX_PROC_ROOT/700/cmdline"
    printf 'Name:\tpython3\nUid:\t%s\t%s\t%s\t%s\n' "$uid" "$uid" "$uid" "$uid" > "$HELIX_PROC_ROOT/700/status"
}

@test "open_plugin_to_moonraker: opens INSTALL_DIR and the plugin to a Moonraker running as another user" {
    stage_private_install 4242

    run open_plugin_to_moonraker
    [ "$status" -eq 0 ]

    local plugin="$INSTALL_DIR/moonraker-plugin"
    [ "$(mode_of "$INSTALL_DIR")" = 711 ] || fail "INSTALL_DIR $(mode_of "$INSTALL_DIR")"
    [ "$(mode_of "$plugin")" = 755 ] || fail "plugin dir $(mode_of "$plugin")"
    [ "$(mode_of "$plugin/tests")" = 755 ] || fail "plugin subdir $(mode_of "$plugin/tests")"
    [ "$(mode_of "$plugin/helix_print.py")" = 644 ] || fail "helix_print.py $(mode_of "$plugin/helix_print.py")"
    [ "$(mode_of "$plugin/tests/test_x.py")" = 644 ] || fail "test_x.py $(mode_of "$plugin/tests/test_x.py")"
    [ "$(mode_of "$plugin/install.sh")" = 755 ] || fail "install.sh $(mode_of "$plugin/install.sh")"
    # Nothing outside the plugin and nothing above INSTALL_DIR.
    [ "$(mode_of "$BATS_TEST_TMPDIR/userdata")" = 700 ] || fail "touched the parent"
    [ "$(mode_of "$INSTALL_DIR/config")" = 700 ] || fail "touched config/"
    [ "$(mode_of "$INSTALL_DIR/config/settings.json")" = 600 ] || fail "touched settings.json"
}

@test "open_plugin_to_moonraker: reads the Moonraker python process, past one that only mentions moonraker.py" {
    stage_private_install 4242
    mkdir -p "$HELIX_PROC_ROOT/100"
    printf '%s\0' /usr/bin/vi /home/lava/moonraker/moonraker/moonraker.py > "$HELIX_PROC_ROOT/100/cmdline"
    printf 'Name:\tvi\nUid:\t0\t0\t0\t0\n' > "$HELIX_PROC_ROOT/100/status"

    run open_plugin_to_moonraker
    [ "$status" -eq 0 ]
    [ "$(mode_of "$INSTALL_DIR")" = 711 ] || fail "took the editor (root) for Moonraker"
}

@test "open_plugin_to_moonraker: leaves the tree alone when Moonraker owns it, runs as root, is not running, or the root is a mod payload" {
    local uid
    for uid in "$(id -u)" 0 none payload; do
        rm -rf "$BATS_TEST_TMPDIR/userdata" "$BATS_TEST_TMPDIR/proc"
        stage_private_install "${uid%%[!0-9]*}"
        [ "$uid" != none ] || rm -rf "$HELIX_PROC_ROOT/700"
        if [ "$uid" = payload ]; then
            printf 'Name:\tpython3\nUid:\t4242\t4242\t4242\t4242\n' > "$HELIX_PROC_ROOT/700/status"
            export HELIX_MOD_PAYLOAD=1
        fi
        run open_plugin_to_moonraker
        unset HELIX_MOD_PAYLOAD
        [ "$status" -eq 0 ]
        [ "$(mode_of "$INSTALL_DIR")" = 700 ] || fail "$uid: INSTALL_DIR opened"
        [ "$(mode_of "$INSTALL_DIR/moonraker-plugin/helix_print.py")" = 600 ] || fail "$uid: plugin opened"
    done
}

@test "the install path opens the plugin to Moonraker right after it sets the tree's owner" {
    run grep -A1 '^    fix_install_ownership$' "$WORKTREE_ROOT/scripts/lib/installer/main.sh"
    contains "open_plugin_to_moonraker" "$output"
}

@test "open_plugin_to_moonraker: INSTALL_DIR gets search only, and a world-readable settings.json stays out of other users' reach" {
    stage_private_install 4242
    # The archive's config/ (0755) and a settings.json the app wrote under umask 022.
    chmod 0755 "$INSTALL_DIR/config"
    chmod 0644 "$INSTALL_DIR/config/settings.json"

    run open_plugin_to_moonraker
    [ "$status" -eq 0 ]

    [ "$(mode_of "$INSTALL_DIR")" = 711 ] || fail "INSTALL_DIR $(mode_of "$INSTALL_DIR"): other users can list it"
    [ "$(mode_of "$INSTALL_DIR/config")" = 700 ] ||
        fail "config/ $(mode_of "$INSTALL_DIR/config"): other users reach settings.json by name"
    [ "$(mode_of "$INSTALL_DIR/moonraker-plugin/helix_print.py")" = 644 ] || fail "the plugin was not opened"
}

@test "open_plugin_to_moonraker: a config/ that links into printer_data is left alone" {
    stage_private_install 4242
    mkdir -p "$BATS_TEST_TMPDIR/printer_data/config/helixscreen"
    chmod 0755 "$BATS_TEST_TMPDIR/printer_data/config/helixscreen"
    rm -rf "$INSTALL_DIR/config"
    ln -s "$BATS_TEST_TMPDIR/printer_data/config/helixscreen" "$INSTALL_DIR/config"

    run open_plugin_to_moonraker
    [ "$status" -eq 0 ]
    [ "$(mode_of "$BATS_TEST_TMPDIR/printer_data/config/helixscreen")" = 755 ] || fail "chmodded printer_data through the link"
}

# =============================================================================
# Stable-only listing: the switched-off stanza (#2147)
# =============================================================================

FIXTURES="$BATS_TEST_DIRNAME/../fixtures/moonraker_stanza"

# on.conf with the stanza's path: pointed at this run's INSTALL_DIR.
fixture_for_install() {
    sed "s|^\(#~ \)\{0,1\}path: /opt/helixscreen$|\1path: $INSTALL_DIR|" "$FIXTURES/$1"
}

@test "the generator writes exactly the stanza the shared fixture holds" {
    # The C++ side switches this text on and off ([2147] tests); both read
    # tests/fixtures/moonraker_stanza, so the two stay one format.
    local got="$BATS_TEST_TMPDIR/got.conf"
    INSTALL_DIR=/opt/helixscreen
    { printf '[server]\nhost: 0.0.0.0\n'; generate_update_manager_config
      printf '\n# The next section keeps its comment.\n[update_manager other]\ntype: web\n'; } > "$got"
    cmp -s "$got" "$FIXTURES/on.conf" || fail "$(diff "$FIXTURES/on.conf" "$got")"
}

@test "switching the stanza off and on maps between the shared fixtures" {
    local conf="$BATS_TEST_TMPDIR/m.conf"
    cp "$FIXTURES/on.conf" "$conf"
    switch_update_manager_section "$conf" off >/dev/null
    cmp -s "$conf" "$FIXTURES/off.conf" || fail "off: $(diff "$FIXTURES/off.conf" "$conf")"
    switch_update_manager_section "$conf" on >/dev/null
    cmp -s "$conf" "$FIXTURES/on.conf" || fail "on: $(diff "$FIXTURES/on.conf" "$conf")"
}

@test "configure_moonraker_updates on beta adds the stanza switched off" {
    local conf restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" >/dev/null
    fake_non_buildroot_os_release
    restart_moonraker() { touch "$restarted"; }
    R2_CHANNEL=dev

    configure_moonraker_updates "pi"

    refute_grep '^\[update_manager helixscreen\]' "$conf"
    grep -qx '#~ \[update_manager helixscreen\]' "$conf" || fail "no switched-off stanza"
    grep -qx "#~ path: $INSTALL_DIR" "$conf" || fail "the switched-off stanza names another path"
    [ ! -e "$restarted" ] || fail "Moonraker restarted for a stanza it does not read"
}

@test "configure_moonraker_updates on stable switches the stanza back on in place" {
    local conf restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    fixture_for_install off.conf > "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" >/dev/null
    fake_non_buildroot_os_release
    restart_moonraker() { touch "$restarted"; }
    R2_CHANNEL=stable

    configure_moonraker_updates "pi"

    fixture_for_install on.conf | cmp -s - "$conf" \
        || fail "not the installer's stanza: $(fixture_for_install on.conf | diff - "$conf")"
    [ -f "$restarted" ] || fail "Moonraker was not restarted to read it"
}

@test "remove_update_manager_section removes a switched-off stanza too" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    cp "$conf" "$BATS_TEST_TMPDIR/before.conf"
    R2_CHANNEL=beta
    add_update_manager_section "$conf" off >/dev/null
    grep -q '^#~ \[update_manager helixscreen\]' "$conf" || fail "setup: nothing switched off"

    remove_update_manager_section "$conf" >/dev/null

    cmp -s "$BATS_TEST_TMPDIR/before.conf" "$conf" || fail "$(diff "$BATS_TEST_TMPDIR/before.conf" "$conf")"
}

@test "configure_moonraker_updates: unsupported removes a switched-off stanza" {
    local conf
    conf=$(setup_moonraker_home)
    fixture_for_install off.conf > "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "zip_deploy.py" "class ZipDeploy(AppDeploy): pass" >/dev/null
    restart_moonraker() { :; }

    configure_moonraker_updates "pi" 2>/dev/null

    refute_grep 'update_manager helixscreen' "$conf"
    grep -q '^\[update_manager other\]' "$conf" || fail "another stanza went too"
}

@test "only the installer's exact switched-off block is switched on or removed" {
    # A user's own commented-out lines: no end line, no space after #~, a header
    # with more after it, a line without the prefix, another section inside.
    local conf="$BATS_TEST_TMPDIR/u.conf" case_text
    for case_text in \
        '#~ [update_manager helixscreen]\n#~ type: web\n#~ channel: beta\n' \
        '# [update_manager helixscreen]\n# channel: beta\n' \
        '#~[update_manager helixscreen]\n#~channel: beta\n#~ # end [update_manager helixscreen]\n' \
        '#~ [update_manager helixscreen] old\n#~ type: web\n#~ # end [update_manager helixscreen]\n' \
        '#~ [update_manager helixscreen]\n# type: web\n#~ # end [update_manager helixscreen]\n' \
        '#~ [update_manager helixscreen]\n#~ [update_manager other]\n#~ # end [update_manager helixscreen]\n'; do
        printf "[server]\nhost: 0.0.0.0\n\n$case_text" > "$conf"
        cp "$conf" "$conf.orig"
        switch_update_manager_section "$conf" on >/dev/null
        cmp -s "$conf.orig" "$conf" || fail "switched on: $(cat "$conf.orig")"
    done
    # A user's "#~ " line after the end line survives removal of our block.
    { cat "$FIXTURES/off.conf"; printf '#~ my own note\n'; } > "$conf"
    remove_update_manager_section "$conf" >/dev/null
    grep -qx '#~ my own note' "$conf" || fail "the user's line went with the stanza"
    refute_grep 'update_manager helixscreen\]$' "$conf"
}

@test "removal leaves a commented-out helixscreen block that is not whole" {
    local conf="$BATS_TEST_TMPDIR/u.conf"
    printf '[server]\nhost: 0.0.0.0\n\n# my note about the old helix block\n#~ [update_manager helixscreen]\n#~ type: web\n#~ path: /old\n#~ [update_manager mine]\n#~ type: git_repo\n#~ path: ~/mine\n' > "$conf"
    cp "$conf" "$conf.orig"

    remove_update_manager_section "$conf" >/dev/null

    cmp -s "$conf.orig" "$conf" || fail "$(diff "$conf.orig" "$conf")"
}

@test "configure_moonraker_updates leaves a damaged switched-off block alone and says so" {
    local conf restarted="$BATS_TEST_TMPDIR/restarted"
    conf=$(setup_moonraker_home)
    # An editor trimmed the blank-line prefix inside the block: no longer whole.
    fixture_for_install off.conf | sed 's/^#~ # end .*$/#~ # end (edited)/' > "$conf"
    cp "$conf" "$BATS_TEST_TMPDIR/before.conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" >/dev/null
    fake_non_buildroot_os_release
    restart_moonraker() { touch "$restarted"; }
    R2_CHANNEL=stable

    configure_moonraker_updates "pi" > "$BATS_TEST_TMPDIR/out" 2>&1

    cmp -s "$BATS_TEST_TMPDIR/before.conf" "$conf" \
        || fail "the file was changed: $(diff "$BATS_TEST_TMPDIR/before.conf" "$conf")"
    grep -q "did not write whole" "$BATS_TEST_TMPDIR/out" || fail "the user was not told"
    [ ! -e "$restarted" ]
}

@test "configure_moonraker_updates on beta migrates an old git_repo stanza before switching it off" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf_with_git_repo "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" >/dev/null
    fake_non_buildroot_os_release
    restart_moonraker() { :; }
    R2_CHANNEL=beta

    configure_moonraker_updates "pi" >/dev/null 2>&1

    refute_grep '^\[update_manager helixscreen\]' "$conf"
    grep -qx '#~ type: web' "$conf" || fail "the switched-off stanza is not type: web: $(cat "$conf")"
    refute_grep 'git_repo' "$conf"
    [ "$(grep -c '^#~ \[update_manager helixscreen\]' "$conf")" -eq 1 ] || fail "not exactly one stanza"
}

@test "configure_moonraker_updates: Z-Mod AD5X allowlist is the one beside Moonraker's config dir" {
    create_zmod_layout
    local asvc="$BATS_TEST_TMPDIR/zmod/root/printer_data/moonraker.asvc"
    printf 'klipper_mcu\nwebcamd\n' > "$asvc"

    configure_moonraker_updates "ad5x"

    grep -qx 'helixscreen' "$asvc" || fail "helixscreen missing from $asvc: $(cat "$asvc")"
}

@test "remove_moonraker_asvc on Z-Mod drops helixscreen from the allowlist beside the config dir" {
    create_zmod_layout
    local asvc="$BATS_TEST_TMPDIR/zmod/root/printer_data/moonraker.asvc"
    printf 'klipper_mcu\nhelixscreen\n' > "$asvc"

    remove_moonraker_asvc "$(find_moonraker_conf)"

    ! grep -qx 'helixscreen' "$asvc" || fail "helixscreen still in $asvc"
}

# =============================================================================
# The community K2 image (#2257) updates HelixScreen itself, so the installer
# leaves Moonraker's HelixScreen entry exactly as it finds it there.
# =============================================================================

# A K2 whose moonraker.conf ($K2_CONF) holds a switched-off entry, on the
# stable channel, where configure_moonraker_updates switches an entry back on.
k2_conf_with_switched_off_entry() {
    K2_CONF=$(setup_moonraker_home)
    local conf="$K2_CONF"
    cp "$WORKTREE_ROOT/tests/fixtures/moonraker_stanza/off.conf" "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    R2_CHANNEL=stable
    rm -f "$INSTALL_DIR/bin/helix-screen"
    fake_moonraker_src "net_deploy.py" "$NET_DEPLOY_MODERN" >/dev/null
    mock_command_script "systemctl" 'exit 0'
    export HELIX_K2_IMAGE_SENTINEL="$BATS_TEST_TMPDIR/etc/.k2_custom"
    mkdir -p "$(dirname "$HELIX_K2_IMAGE_SENTINEL")"
    cp "$conf" "$BATS_TEST_TMPDIR/before.conf"
}

@test "configure_moonraker_updates: the K2 community image's entry is left as it is" {
    k2_conf_with_switched_off_entry
    local conf="$K2_CONF"
    : > "$HELIX_K2_IMAGE_SENTINEL"

    configure_moonraker_updates "k2" 2>/dev/null

    cmp -s "$BATS_TEST_TMPDIR/before.conf" "$conf" || fail "the image's moonraker.conf was edited: $(diff "$BATS_TEST_TMPDIR/before.conf" "$conf")"
}

@test "configure_moonraker_updates: a stock K2's switched-off entry is switched back on for stable" {
    k2_conf_with_switched_off_entry
    local conf="$K2_CONF"

    configure_moonraker_updates "k2" 2>/dev/null

    grep -q '^\[update_manager helixscreen\]' "$conf" || fail "the entry stayed switched off on a stock K2"
}

@test "detect_moonraker_integration: the plan adds no update entry on the K2 community image" {
    local conf
    conf=$(setup_moonraker_home)
    create_moonraker_conf "$conf"
    MOONRAKER_CONF_PATHS="$conf"
    R2_CHANNEL=stable
    export HELIX_K2_IMAGE_SENTINEL="$BATS_TEST_TMPDIR/etc/.k2_custom"
    mkdir -p "$(dirname "$HELIX_K2_IMAGE_SENTINEL")"

    detect_moonraker_integration "k2"
    case " $MOONRAKER_ADDS " in *" update-manager "*) ;; *) fail "a stock K2's plan lacks the entry: '$MOONRAKER_ADDS'" ;; esac

    : > "$HELIX_K2_IMAGE_SENTINEL"
    printf 'klipper\nmoonraker\n' > "$(dirname "$(dirname "$conf")")/moonraker.asvc"
    detect_moonraker_integration "k2"
    case " $MOONRAKER_ADDS " in *update-manager*) fail "the image's plan adds the entry: '$MOONRAKER_ADDS'" ;; esac
    [ "$MOONRAKER_ADDS" = "allowlist" ] || fail "the image's plan lacks the allowlist: '$MOONRAKER_ADDS'"
}

@test "configure_moonraker_updates: the K2 community image still gets the allowlist and a current release_info.json" {
    k2_conf_with_switched_off_entry
    local conf="$K2_CONF"
    : > "$HELIX_K2_IMAGE_SENTINEL"
    local asvc
    asvc="$(dirname "$(dirname "$conf")")/moonraker.asvc"
    printf 'klipper\nmoonraker\n' > "$asvc"
    mkdir -p "$INSTALL_DIR/bin"
    printf '#!/bin/sh\necho "helix-screen v1.2.0-alpha.6"\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    printf '{"project_name":"helixscreen","version":"v1.0.3"}\n' > "$INSTALL_DIR/release_info.json"

    configure_moonraker_updates "k2" 2>/dev/null

    cmp -s "$BATS_TEST_TMPDIR/before.conf" "$conf" || fail "the image's moonraker.conf was edited"
    grep -qx 'helixscreen' "$asvc" || fail "helixscreen missing from $asvc"
    grep -q '"version":"v1.2.0-alpha.6"' "$INSTALL_DIR/release_info.json" \
        || fail "release_info.json kept a stale version: $(cat "$INSTALL_DIR/release_info.json")"
}
