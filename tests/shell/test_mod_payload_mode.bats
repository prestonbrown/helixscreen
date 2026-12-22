#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Payload mode end to end (lib/installer).
#
# On a host whose firmware is a mod with its own git tree (Forge-X / Z-Mod),
# the payload contract is the DEFAULT (auto-detected 2026-08-31): the mod owns
# the UI service and the OTA, so a bare install replaces the payload root's
# CONTENTS in place (never mv/rm -rf of the root), preserves config/ and
# platform/, writes no service files, and leaves every Moonraker conf alone
# except for a stanza in the mod's user.moonraker.conf, written only when a
# Moonraker update can replace the payload safely.
# The flags are overrides: --standalone escapes to a self-managed install,
# --payload-root overrides where. The old --mod-payload spellings stay
# accepted as deprecated aliases / a compat no-op.
#
# Covers the brief's five mode properties (a)-(e) plus the six carry-items
# routed here from earlier task reviews:
#   1. start_service short-circuits on HOST_SERVICE_MECHANISM, not a flag
#   2. a standalone install on a mod host warns it will not be started
#   3. HELIX_MOD_PAYLOAD is settable only by the probe/flags, never the env
#   4. detect_tmp_dir never auto-stages inside the mod tree
#   5. the LOG_LEVEL migration is keyed on the host capability, not on
#      PAYLOAD_ENV_PRESERVED
#   6. the user.moonraker.conf stanza write is gated on payload_updater_blocker

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    # helix-launcher.sh runs `killall helix-watchdog helix-screen ...`, which is
    # not scoped to this test. bats runs FILES in parallel, so an unmocked run
    # reaches across and kills the long-lived instance test_headless_display.bats
    # is driving - it dies cleanly mid-startup and that test fails for no reason
    # of its own.
    mock_command_script "killall" 'exit 0'
    # clean_old_installation asks pidof whether the UI is still up. Unmocked
    # that is a host-reaching lookup, and pidof does not exist off Linux.
    mock_command_script "pidof" 'exit 1'
    # The flows below stop and start the app, and bats runs files in parallel,
    # so a sibling file may have a live instance up at the same time. Hold the
    # shared app lock so only one file owns an instance at a time.
    helix_app_lock_acquire
    install_gnu_sed_shim
    install_gnu_stat_shim

    # The uninstall/clean paths below call systemctl whenever the HOST has
    # systemd (detect_init_system), and the helixscreen-update.* sweep is not
    # even gated on INIT_SYSTEM. Unstubbed, every such call raises a polkit
    # prompt on a dev desktop - one per systemctl, since "|| true" swallows
    # the error but not the auth dialog. Same pattern as test_uninstall.bats.
    mock_command_script "systemctl" 'exit 0'

    SANDBOX="$BATS_TEST_TMPDIR/root"
    MOD_ROOT="$SANDBOX/usr/data/config/mod"
    mkdir -p "$MOD_ROOT/.shell"
    touch "$MOD_ROOT/.shell/platform.sh"

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED \
          _HELIX_PLATFORM_SOURCED _HELIX_REQUIREMENTS_SOURCED \
          _HELIX_FORGEX_SOURCED _HELIX_RELEASE_SOURCED \
          _HELIX_SERVICE_SOURCED _HELIX_MOONRAKER_SOURCED \
          _HELIX_UNINSTALL_SOURCED _HELIX_PLAN_SOURCED _HELIX_MAIN_SOURCED
    export SUDO=""

    # Production module order (bundle-installer.sh), minus the modules this
    # suite has no call path into (their uninstall-time callers are type-
    # guarded, so their absence is exercised, not hidden).
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/requirements.sh"
    source_forgex_patched
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
    source_main_patched

    # Capture log output so mode messages are assertable. Must come AFTER
    # common.sh, which defines the real (stderr + ANSI) implementations.
    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }
    export -f log_info log_warn log_error log_success

    # Tests never run under NoNewPrivileges.
    _has_no_new_privs() { return 1; }
    export -f _has_no_new_privs

    HOST_MOD_ROOT="$MOD_ROOT"
    HOST_MOD_CHROOT="$SANDBOX/usr/data/.mod/.forge-x"
    HOST_CHROOT_STATE="outside:$HOST_MOD_CHROOT"
    HOST_SERVICE_MECHANISM="mod-managed"
    HOST_OWNS_COMPETING_UIS=1
    HOST_INSTALL_ROOT="$(dirname "$MOD_ROOT")/mod_data/helixscreen"
    HOST_CONFIG_DIR="${HOST_INSTALL_ROOT}/config"
    HOST_MOONRAKER_USER_CONF="$SANDBOX/usr/data/config/mod_data/user.moonraker.conf"
    HOST_PLATFORM_HOOK_KEY="ad5x-forgex"
    HOST_LEGACY_INSTALL_ROOT=""
    HOST_LEGACY_INIT_SCRIPT=""

    HELIX_MOD_PAYLOAD=""
    MOD_PAYLOAD_ROOT=""

    # Keep every state sweep inside the sandbox.
    export HELIX_STATE_VAR_LIB="$SANDBOX/var/lib/helixscreen"
    export HELIX_STATE_ROOT_HOME="$SANDBOX/root/.helixscreen"
    export KLIPPER_HOME="$SANDBOX/root"

    TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    mkdir -p "$TMP_DIR"
    INSTALL_DIR="$HOST_INSTALL_ROOT"
}

teardown() {
    helix_app_lock_release
}

# forgex.sh sourced PRISTINE: the module derives its mod tree from the probe
# (HOST_MOD_ROOT, set in this setup), so no path rewriting is needed. A sed
# rewrite of its /opt/config literals is exactly what masked the AD5X
# host-side layout derivation from this suite.
source_forgex_patched() {
    unset _HELIX_FORGEX_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/forgex.sh"
}

# main.sh defines mod_payload_mode_block + parse_installer_args. Its
# source-time traps are stripped: an ERR trap left armed inside a bats test
# fires on the first failing assertion into an undefined error_handler.
source_main_patched() {
    local patched="$BATS_TEST_TMPDIR/main.sh"
    sed -e "/^trap /d" \
        "$WORKTREE_ROOT/scripts/lib/installer/main.sh" > "$patched"
    unset _HELIX_MAIN_SOURCED
    # shellcheck disable=SC1090
    . "$patched"
}

# A payload root as the rig has it: our tree inside the mod's git tree, with
# operator-authored config, deployed platform hooks, and stale payload
# entries a real update must replace.
seed_payload_root() {
    mkdir -p "$INSTALL_DIR/bin" "$INSTALL_DIR/config" "$INSTALL_DIR/platform" \
             "$INSTALL_DIR/ui_xml" "$INSTALL_DIR/assets"
    create_fake_mips_elf "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    printf 'OLD\n' > "$INSTALL_DIR/bin/old-lib.so"
    printf 'OLD\n' > "$INSTALL_DIR/ui_xml/old.xml"
    printf 'OLD\n' > "$INSTALL_DIR/assets/STALE-ASSET.bin"
    printf 'HELIX_CONFIG_DIR=/opt/config/mod_data/helixscreen/config\nHELIX_LOG_LEVEL=info\n' \
        > "$INSTALL_DIR/config/helixscreen.env"
    cp "$INSTALL_DIR/config/helixscreen.env" "$BATS_TEST_TMPDIR/env.operator"
    printf '{"operator":true}\n' > "$INSTALL_DIR/config/settings.json"
    printf '#!/bin/sh\n# deployed platform hooks\n' > "$INSTALL_DIR/platform/hooks.sh"
    chmod +x "$INSTALL_DIR/platform/hooks.sh"
    cp "$INSTALL_DIR/platform/hooks.sh" "$BATS_TEST_TMPDIR/hooks.operator"
}

# Release tarball for an ad5x payload (MIPS binary; ad5x validates mipsel).
# Every entry is distinguishable from the seeded root's so each half of the
# replace/preserve contract has its own marker.
create_payload_tarball() {
    local want_env="${1:-yes}"
    local staging="$BATS_TEST_TMPDIR/staging"
    rm -rf "$staging"
    mkdir -p "$staging/helixscreen/bin" "$staging/helixscreen/config" \
             "$staging/helixscreen/ui_xml" "$staging/helixscreen/assets/fonts"
    create_fake_mips_elf "$staging/helixscreen/bin/helix-screen"
    chmod +x "$staging/helixscreen/bin/helix-screen"
    printf 'NEW\n' > "$staging/helixscreen/bin/helix-new-lib.so"
    printf 'NEW\n' > "$staging/helixscreen/ui_xml/new.xml"
    printf 'NEW\n' > "$staging/helixscreen/assets/fonts/new-font.bin"
    printf '{"bundled":true}\n' > "$staging/helixscreen/config/settings.json"
    printf '{"new":true}\n' > "$staging/helixscreen/config/new-default.json"
    mkdir -p "$staging/helixscreen/config/themes"
    printf '#!/bin/sh\n# NEW init\n' > "$staging/helixscreen/config/helixscreen.init"
    printf '[]\n' > "$staging/helixscreen/config/tool_spools.json"
    printf 'shipped\n' > "$staging/helixscreen/config/themes/custom.json"
    if [ "$want_env" = "yes" ]; then
        printf '# Bundled default\nHELIX_LOG_LEVEL=info\n' \
            > "$staging/helixscreen/config/helixscreen.env"
    fi
    tar -czf "$TMP_DIR/helixscreen.tar.gz" -C "$staging" helixscreen
    rm -rf "$staging"
}

# (a) In-place contents replacement: config/ and platform/ survive, bin/ goes

@test "payload install: replaces contents in place, config/ and platform/ preserved" {
    HELIX_MOD_PAYLOAD=1
    seed_payload_root
    create_payload_tarball
    printf '#!/bin/sh\n# OLD init\n' > "$INSTALL_DIR/config/helixscreen.init"
    printf '[{"operator":1}]\n' > "$INSTALL_DIR/config/tool_spools.json"
    mkdir -p "$INSTALL_DIR/config/themes"
    printf 'mine\n' > "$INSTALL_DIR/config/themes/custom.json"
    local inode_before
    inode_before=$(stat -c %i "$INSTALL_DIR")

    extract_release "ad5x"

    # The root itself is never moved or removed - same inode.
    [ "$(stat -c %i "$INSTALL_DIR")" = "$inode_before" ] \
        || fail "the payload root was replaced instead of updated in place"

    # Payload contents ARE replaced.
    [ ! -e "$INSTALL_DIR/bin/old-lib.so" ]
    [ -f "$INSTALL_DIR/bin/helix-new-lib.so" ]
    [ -x "$INSTALL_DIR/bin/helix-screen" ]
    [ ! -e "$INSTALL_DIR/ui_xml/old.xml" ]
    [ -f "$INSTALL_DIR/ui_xml/new.xml" ]
    [ ! -e "$INSTALL_DIR/assets/STALE-ASSET.bin" ]
    [ -f "$INSTALL_DIR/assets/fonts/new-font.bin" ]

    # config/ preserved: the operator's files win, new defaults land.
    cmp -s "$BATS_TEST_TMPDIR/env.operator" "$INSTALL_DIR/config/helixscreen.env" \
        || fail "operator helixscreen.env was modified"
    grep -q '^HELIX_LOG_LEVEL=info$' "$INSTALL_DIR/config/helixscreen.env"
    [ -f "$INSTALL_DIR/config/helixscreen.env.new" ]
    grep -q '"operator":true' "$INSTALL_DIR/config/settings.json"
    [ -f "$INSTALL_DIR/config/new-default.json" ]
    grep -q 'NEW init' "$INSTALL_DIR/config/helixscreen.init" \
        || fail "the shipped init script kept the old payload's copy"
    grep -q '"operator":1' "$INSTALL_DIR/config/tool_spools.json" || fail "user tool_spools.json replaced"
    grep -q mine "$INSTALL_DIR/config/themes/custom.json" || fail "user theme replaced"

    # platform/ preserved byte-for-byte.
    cmp -s "$BATS_TEST_TMPDIR/hooks.operator" "$INSTALL_DIR/platform/hooks.sh" \
        || fail "deployed platform hooks were modified"
    [ -x "$INSTALL_DIR/platform/hooks.sh" ]
}

@test "payload install: a fresh payload root (--payload-root outside the tree) is populated" {
    HELIX_MOD_PAYLOAD=1
    INSTALL_DIR="$SANDBOX/usr/data/helixscreen"
    create_payload_tarball

    extract_release "ad5x"

    [ -x "$INSTALL_DIR/bin/helix-screen" ]
    grep -q '# Bundled default' "$INSTALL_DIR/config/helixscreen.env"
    [ ! -f "$INSTALL_DIR/config/helixscreen.env.new" ]
    [ -f "$INSTALL_DIR/config/new-default.json" ]
}

# (b)+(c) Moonraker confs: the mod's stays byte-identical; the user conf gets
# a stanza when a Moonraker update can replace the payload safely
# (payload_updater_blocker), and only then

# A Forge-X payload a Moonraker update may replace: its settings are a link
# into printer_data, and the mod's chroot reaches the root by the spelling the
# service uses. Moonraker's own support for asset_name is the caller's call.
updatable_payload() {
    mkdir -p "$SANDBOX/usr/data/config/mod_data" "$INSTALL_DIR/config" "$SANDBOX/pd/helixscreen"
    printf '{}\n' > "$SANDBOX/pd/helixscreen/settings.json"
    ln -sfn "$SANDBOX/pd/helixscreen/settings.json" "$INSTALL_DIR/config/settings.json"
    HELIX_CHROOT_DAEMON_DIR="/opt/config/mod_data/helixscreen"
    mkdir -p "${HOST_MOD_CHROOT}${HELIX_CHROOT_DAEMON_DIR}"
    printf '[server]\n[update_manager forge-x]\ntype: git_repo\n' > "$MOD_ROOT/moonraker.conf"
    cp "$MOD_ROOT/moonraker.conf" "$BATS_TEST_TMPDIR/mod-conf.original"
    printf '[authorization]\n' > "$HOST_MOONRAKER_USER_CONF"
    cp "$HOST_MOONRAKER_USER_CONF" "$BATS_TEST_TMPDIR/user-conf.original"
    HELIX_MOD_PAYLOAD=1
    restart_moonraker() { echo "RESTART"; }
}

moonraker_reads() {
    eval "moonraker_asset_name_support() { echo '$1'; }"
}

@test "payload install: the stanza goes to the user conf, restarts Moonraker, and uninstall takes it back" {
    updatable_payload
    moonraker_reads unsupported
    configure_moonraker_updates "ad5m" > "$BATS_TEST_TMPDIR/out" 2>&1
    grep -q '^\[update_manager helixscreen\]' "$HOST_MOONRAKER_USER_CONF" \
        || fail "no stanza in the user conf: $(cat "$BATS_TEST_TMPDIR/out")"
    grep -qx 'type: web' "$HOST_MOONRAKER_USER_CONF"
    grep -qx 'path: /opt/config/mod_data/helixscreen' "$HOST_MOONRAKER_USER_CONF" \
        || fail "path: is not the spelling the chroot's Moonraker reaches: $(grep '^path:' "$HOST_MOONRAKER_USER_CONF")"
    refute_grep '^\[update_manager\]$' "$HOST_MOONRAKER_USER_CONF"
    cmp -s "$BATS_TEST_TMPDIR/mod-conf.original" "$MOD_ROOT/moonraker.conf" \
        || fail "the mod's own moonraker.conf was modified"
    grep -q RESTART "$BATS_TEST_TMPDIR/out" || fail "Moonraker was not restarted to read the stanza"

    remove_update_manager_section >/dev/null 2>&1
    cmp -s "$BATS_TEST_TMPDIR/user-conf.original" "$HOST_MOONRAKER_USER_CONF" \
        || fail "the user conf is not back to what it was: $(cat "$HOST_MOONRAKER_USER_CONF")"
}

# ad5x's zip is not the release's first asset, which is all an old Moonraker fetches.
@test "payload install: the updater stays off, and says why, where it would break the install" {
    local name reads platform change want
    while IFS='|' read -r name reads platform change want; do
        rm -rf "$SANDBOX/usr/data/config/mod_data" "$SANDBOX/pd" "${HOST_MOD_CHROOT:?}/opt"
        INSTALL_DIR="$HOST_INSTALL_ROOT"
        updatable_payload
        moonraker_reads "$reads"
        case $change in
            settings) rm -f "$INSTALL_DIR/config/settings.json"; printf '{}\n' > "$INSTALL_DIR/config/settings.json" ;;
            env) printf 'HELIX_KEY=only\n' > "$INSTALL_DIR/config/helixscreen.env" ;;
            unreachable) rm -rf "${HOST_MOD_CHROOT:?}${HELIX_CHROOT_DAEMON_DIR}" ;;
            standalone) HELIX_MOD_PAYLOAD="" ;;
            modtree)
                INSTALL_DIR="$MOD_ROOT/.bin/helixscreen"
                HELIX_CHROOT_DAEMON_DIR=""
                mkdir -p "$INSTALL_DIR/config" "${HOST_MOD_CHROOT}${INSTALL_DIR}"
                want="$INSTALL_DIR" ;;
        esac
        run configure_moonraker_updates "$platform"
        [ "$status" -eq 0 ] || fail "row: $name: the refusal aborted the install: $output"
        cmp -s "$BATS_TEST_TMPDIR/user-conf.original" "$HOST_MOONRAKER_USER_CONF" \
            || fail "row: $name: the user conf was written"
        [ -z "$want" ] || [[ "$output" == *"$want"* ]] || fail "row: $name: does not say why: $output"
    done <<'ROWS'
old Moonraker, not the first asset|unsupported|ad5x||first asset
settings inside the root|supported|ad5m|settings|settings live inside
env inside the root|supported|ad5m|env|settings live inside
root Moonraker cannot reach|supported|ad5m|unreachable|cannot reach
standalone install|supported|ad5m|standalone|
root inside the mod tree|supported|ad5m|modtree|.
ROWS
    updatable_payload
    moonraker_reads supported
    HELIX_MOD_PAYLOAD=1 INSTALL_DIR="$HOST_INSTALL_ROOT"
    configure_moonraker_updates "ad5x" > "$BATS_TEST_TMPDIR/out" 2>&1
    grep -q '^\[update_manager helixscreen\]' "$HOST_MOONRAKER_USER_CONF" \
        || fail "a Moonraker that reads asset_name got no stanza: $(cat "$BATS_TEST_TMPDIR/out")"
}

@test "payload install: a blocked payload loses the stanza an earlier install wrote" {
    updatable_payload
    moonraker_reads unsupported
    printf '[update_manager helixscreen]\ntype: web\npath: /opt/config/mod_data/helixscreen\n' \
        >> "$HOST_MOONRAKER_USER_CONF"

    configure_moonraker_updates "ad5x" > "$BATS_TEST_TMPDIR/out" 2>&1

    refute_grep 'update_manager helixscreen' "$HOST_MOONRAKER_USER_CONF"
    grep -q '^\[authorization\]' "$HOST_MOONRAKER_USER_CONF" || fail "the rest of the user conf went too"
    grep -q RESTART "$BATS_TEST_TMPDIR/out" || fail "Moonraker kept the removed stanza loaded"
}

# (d) Uninstall: exactly the payload subtree, display mode restored first,
# stanza dropped, nothing else under the mod tree touched

@test "payload uninstall: removes exactly the payload subtree, restores display mode, drops the stanza" {
    HELIX_MOD_PAYLOAD=1
    seed_payload_root
    # Mod-tree furniture that must survive untouched.
    printf '# mod bootstrap\n' > "$MOD_ROOT/.shell/helixscreen.sh"
    mkdir -p "$MOD_ROOT/.root"
    printf '#!/bin/sh\n' > "$MOD_ROOT/.root/S80guppyscreen"
    # Display mode taken over at install time, record parked in mod_data.
    mkdir -p "$SANDBOX/usr/data/config/mod_data"
    printf "[Variables]\ndisplay = 'HEADLESS'\n" \
        > "$SANDBOX/usr/data/config/mod_data/variables.cfg"
    printf 'GUPPY\n' \
        > "$SANDBOX/usr/data/config/mod_data/helixscreen_prev_display"
    # The stanza this install wrote into the user conf.
    printf '[authorization]\n[update_manager helixscreen]\ntype: web\n' \
        > "$HOST_MOONRAKER_USER_CONF"

    AD5M_FIRMWARE="forge_x"
    # Keep the sysv sweeps off the real host /etc.
    HELIX_INIT_SCRIPTS="$SANDBOX/nonexistent/helixscreen-init"
    detect_init_system() { INIT_SYSTEM="sysv"; }
    export -f detect_init_system
    kill_process_by_name() { return 1; }
    export -f kill_process_by_name

    find "$MOD_ROOT" | LC_ALL=C sort > "$BATS_TEST_TMPDIR/modtree.before"

    printf '%s\n' "$INSTALL_DIR" > "$(host_payload_root_record)"

    run uninstall "ad5x"
    [ "$status" -eq 0 ]
    [ ! -e "$(host_payload_root_record)" ] || fail "the payload-root record was not consumed"

    find "$MOD_ROOT" | LC_ALL=C sort > "$BATS_TEST_TMPDIR/modtree.after"

    # The mod's tree is untouched in full - the payload root sits BESIDE it,
    # so an uninstall must leave the tree byte-identical, nothing added or
    # removed.
    [ -z "$(LC_ALL=C comm -13 "$BATS_TEST_TMPDIR/modtree.before" "$BATS_TEST_TMPDIR/modtree.after")" ] \
        || fail "uninstall left new files under the mod tree"
    [ -z "$(LC_ALL=C comm -23 "$BATS_TEST_TMPDIR/modtree.before" "$BATS_TEST_TMPDIR/modtree.after")" ] \
        || fail "uninstall removed paths under the mod tree"

    # The payload subtree itself is gone, root and all.
    [ ! -e "$INSTALL_DIR" ] || fail "the payload root survived the uninstall"

    # Display mode restored from the install-time record.
    grep -q "display = 'GUPPY'" "$SANDBOX/usr/data/config/mod_data/variables.cfg" \
        || fail "the display mode was not restored"
    # The stanza is gone from the user conf.
    refute_grep 'update_manager helixscreen' "$HOST_MOONRAKER_USER_CONF"
}

@test "payload uninstall: honors the run's --payload-root, not the probed mod root" {
    # The uninstall sweep list must carry the run's ACTUAL INSTALL_DIR. A
    # custom root outside the fixed HELIX_INSTALL_DIRS six must be removed by
    # the run that targeted it, and a stale in-tree root that this run did NOT
    # target must survive (the mod's, not ours to take).
    local custom_root="$SANDBOX/payload-root/helixscreen"
    HELIX_MOD_PAYLOAD=1
    MOD_PAYLOAD_ROOT="$custom_root"

    # The payload this run owns: seeded at the custom root.
    INSTALL_DIR="$custom_root"
    seed_payload_root
    # A stale payload at the probed in-tree root from an older layout.
    mkdir -p "$HOST_INSTALL_ROOT/stale-bin"
    printf 'STALE\n' > "$HOST_INSTALL_ROOT/stale-bin/helix-screen"

    # What set_install_paths left behind before the mode block ran.
    INSTALL_DIR="$HOST_INSTALL_ROOT"

    AD5M_FIRMWARE="forge_x"
    HELIX_INIT_SCRIPTS="$SANDBOX/nonexistent/helixscreen-init"
    detect_init_system() { INIT_SYSTEM="sysv"; }
    export -f detect_init_system
    kill_process_by_name() { return 1; }
    export -f kill_process_by_name

    # Apply the root override the way main() does (direct call: the override
    # must land in THIS shell's INSTALL_DIR).
    mod_payload_mode_block > /dev/null 2>&1
    [ "$INSTALL_DIR" = "$custom_root" ] \
        || fail "setup: INSTALL_DIR='$INSTALL_DIR' (the override did not land)"

    run uninstall "ad5x"
    [ "$status" -eq 0 ]

    [ ! -d "$custom_root" ] \
        || fail "the run's --mod-payload-root payload was not removed (false uninstalled)"
    [ -f "$HOST_INSTALL_ROOT/stale-bin/helix-screen" ] \
        || fail "a stale in-tree root this run did not target was removed"
}

@test "standalone uninstall: a mod-owned payload root stays skipped, not removed" {
    # Coherent with the skip-not-exit sweeps: a run that is NOT in the
    # payload contract (--standalone, or any HELIX_MOD_PAYLOAD-unarmed run)
    # never removes the mod's payload root. A bare uninstall on a mod host
    # auto-arms and removes it instead - covered by the test above.
    HELIX_MOD_PAYLOAD=""
    STANDALONE_INSTALL=1
    seed_payload_root
    AD5M_FIRMWARE=""
    HELIX_INIT_SCRIPTS="$SANDBOX/nonexistent/helixscreen-init"
    detect_init_system() { INIT_SYSTEM="sysv"; }
    export -f detect_init_system
    kill_process_by_name() { return 1; }
    export -f kill_process_by_name

    run uninstall "ad5x"
    [ "$status" -eq 0 ]
    [ -d "$INSTALL_DIR" ] || fail "a standalone uninstall removed the mod's payload root"
}

# (e) Disk check survives a root whose parent walk ends at "/"

# Mode block: root precedence + the OTA-clean warning (Open Decision 1)

@test "mode block: warns that a payload root inside the mod tree does not survive a Forge-X OTA" {
    # The warning reaches an operator-chosen IN-TREE root (--payload-root into
    # the mod's git tree) - the probed default lives outside it.
    HELIX_MOD_PAYLOAD=1
    MOD_PAYLOAD_ROOT="$MOD_ROOT/.bin/helixscreen"
    INSTALL_DIR="$MOD_ROOT/.bin/helixscreen"

    run mod_payload_mode_block
    [ "$status" -eq 0 ]
    [ "$INSTALL_DIR" = "$MOD_ROOT/.bin/helixscreen" ]
    contains "inside the firmware mod's git tree" "$output"
    contains "OTA" "$output"
    # The suggested durable root is the mod_data sibling - the same place the
    # probed default lives, derived per shape: this fixture is the AD5X's.
    [[ "$output" == *"--payload-root $SANDBOX/usr/data/config/mod_data/helixscreen"* ]] \
        || fail "the AD5X shape must suggest its own mod_data sibling, not a pinned literal"
}

# Carry-item 1: start_service short-circuits on the host capability

@test "start_service stands down on a mod-managed host without the flag (operator INSTALL_DIR seam)" {
    HOST_SERVICE_MECHANISM="mod-managed"
    HELIX_MOD_PAYLOAD=""
    INIT_SYSTEM="sysv"
    # Deliberately absent: the old failure was the whole install running and
    # then dying here with a misleading "not executable" error.
    INIT_SCRIPT_DEST="$SANDBOX/etc/init.d/S90helixscreen"

    run start_service "ad5x"
    [ "$status" -eq 0 ] \
        || fail "start_service did not stand down on a mod-managed host: $output"
}

# A payload install whose run stopped a running UI starts it again, through the
# mod's chroot the way boot does: the display was already HelixScreen's, so
# leaving it dark until a reboot is a blank screen for anyone who updates.
# The fakes below: helix-screen "runs" while $RUNNING exists, the chroot's
# init script `stop` removes it, and the host's chroot(8) records each call
# and brings it back on start/restart.
_payload_update_fakes() { # chroot exit status for start/restart
    RUNNING="$BATS_TEST_TMPDIR/running"
    CALLS="$BATS_TEST_TMPDIR/chroot.calls"
    : > "$CALLS"
    HELIX_MOD_PAYLOAD=1
    INIT_SYSTEM="sysv"
    HELIX_INIT_SCRIPTS=""
    INIT_SCRIPT_DEST="$HOST_MOD_CHROOT/etc/init.d/S80helixscreen"
    mkdir -p "$(dirname "$INIT_SCRIPT_DEST")"
    printf '#!/bin/sh\n[ "$1" = stop ] && rm -f "%s"\nexit 0\n' "$RUNNING" > "$INIT_SCRIPT_DEST"
    chmod +x "$INIT_SCRIPT_DEST"
    mock_command_script "pidof" "[ \"\$1\" = helix-screen ] && [ -f '$RUNNING' ] && echo 9999999 && exit 0; exit 1"
    mock_command_script "chroot" "echo \"\$*\" >> '$CALLS'
case \"\$3\" in start|restart) [ ${1:-0} -eq 0 ] && touch '$RUNNING'; exit ${1:-0} ;; esac
exit 0"
    mock_command_script "sleep" 'exit 0'
    # The binary as the chroot sees it: the start runs it from there.
    mkdir -p "$HOST_MOD_CHROOT$INSTALL_DIR/bin"
    printf '#!/bin/sh\n' > "$HOST_MOD_CHROOT$INSTALL_DIR/bin/helix-screen"
    chmod +x "$HOST_MOD_CHROOT$INSTALL_DIR/bin/helix-screen"
}

# What start_service finds: the UI "stopped" by it, still "running", or "none".
# fake: "ok", "fails" (chroot start exits 1), "silent" (exits 0, no UI), "late" (fails with the UI up).
# calls: the init script action expected, or - for none. summary: "running", "reboot" or unchecked.
@test "after a payload install or update the UI runs through the mod chroot, or the summary asks for a reboot" {
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/plan.sh"
    local name before fake change calls summary
    while IFS='|' read -r name before fake change calls summary; do
        echo "row: $name"
        rm -rf "$HOST_MOD_CHROOT" "$BATS_TEST_TMPDIR/running"
        HOST_CHROOT_STATE="outside:$HOST_MOD_CHROOT" HELIX_SELF_UPDATE="" HELIX_UI_CONFIRMED="" HELIX_UI_WAS_RUNNING="" HELIX_UI_START_FAILED="" HELIX_CHROOT_DAEMON_DIR=""
        _payload_update_fakes "$([ "$fake" = fails ] && echo 1 || echo 0)"
        [ "$before" = none ] || touch "$RUNNING"
        [ "$before" != stopped ] || stop_service "ad5x" >/dev/null
        case $fake in
            silent) mock_command_script "chroot" "echo \"\$*\" >> '$CALLS'; exit 0" ;;
            late) mock_command_script "chroot" "echo \"\$*\" >> '$CALLS'; touch '$RUNNING'; echo 'Failed to start helixscreen'; exit 1" ;;
        esac
        case $change in
            inside)
                HOST_CHROOT_STATE="inside"
                printf '#!/bin/sh\necho "direct $1" >> "%s"\n[ "$1" = start ] && touch "%s"\nexit 0\n' \
                    "$CALLS" "$RUNNING" > "$INIT_SCRIPT_DEST" ;;
            no-binary) rm -f "$HOST_MOD_CHROOT$INSTALL_DIR/bin/helix-screen" ;;
            chroot-spelling)
                HELIX_CHROOT_DAEMON_DIR="/opt/config/mod_data/helixscreen"
                mkdir -p "$HOST_MOD_CHROOT$HELIX_CHROOT_DAEMON_DIR/bin"
                mv "$HOST_MOD_CHROOT$INSTALL_DIR/bin/helix-screen" "$HOST_MOD_CHROOT$HELIX_CHROOT_DAEMON_DIR/bin/" ;;
            self-update) HELIX_SELF_UPDATE=1 ;;
        esac
        start_service "ad5x" > "$BATS_TEST_TMPDIR/out" 2>&1 || fail "row: $name: start failure was fatal: $(cat "$BATS_TEST_TMPDIR/out")"
        case $calls in
            -) [ ! -s "$CALLS" ] || fail "row: $name: ran: $(cat "$CALLS")" ;;
            direct) grep -qx "direct start" "$CALLS" && ! grep -q "^$HOST_MOD_CHROOT " "$CALLS" || fail "row: $name: $(cat "$CALLS")" ;;
            *) grep -qx "$HOST_MOD_CHROOT /etc/init.d/S80helixscreen $calls" "$CALLS" || fail "row: $name: $(cat "$CALLS")" ;;
        esac
        [ -n "$summary" ] || continue
        plan_starts_ui || [ "$summary" != running ] || fail "row: $name: the step is titled as if nothing starts"
        run print_summary v1.2.3
        if [ "$summary" = running ]; then
            contains "is running" "$output"
            lacks "Reboot" "$output"
        else
            lacks "HelixScreen is running" "$(cat "$BATS_TEST_TMPDIR/out")"
            contains "Reboot" "$output"
            lacks "is running" "$output"
        fi
    done <<'ROWS'
update, UI stopped by it|stopped|ok||start|running
install over a running UI|running|ok||restart|
run from inside the chroot|stopped|ok|inside|direct|
binary under the chroot's spelling|stopped|ok|chroot-spelling|start|
fresh install, no UI|none|ok||-|reboot
chroot start fails|stopped|fails||start|reboot
start exits 0, no UI|stopped|silent||start|reboot
start fails, UI up|stopped|late||start|running
no binary in the chroot|stopped|ok|no-binary|-|reboot
self-update, the watchdog restarts|running|ok|self-update|-|
ROWS
}

@test "the reboot note follows only a UI that did not start" {
    _payload_update_fakes 0
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/plan.sh"
    touch "$RUNNING"
    stop_service "ad5m"
    start_service "ad5m" > "$BATS_TEST_TMPDIR/out" 2>&1
    run print_reboot_note ad5m
    lacks "reboot" "$output"
    HELIX_UI_CONFIRMED=""
    run print_reboot_note ad5m
    contains "reboot" "$output"
    run print_reboot_note pi
    lacks "reboot" "$output"
}

@test "payload update of an adopted legacy root leaves its host service to the reboot" {
    # An adopted /opt/helixscreen boots from the host's S90, which the chroot
    # cannot reach; the chroot's script would start nothing of it.
    _payload_update_fakes 0
    INSTALL_DIR="$SANDBOX/opt/helixscreen"
    HOST_LEGACY_INSTALL_ROOT="$INSTALL_DIR"
    mkdir -p "$HOST_MOD_CHROOT$INSTALL_DIR/bin"
    printf '#!/bin/sh\n' > "$HOST_MOD_CHROOT$INSTALL_DIR/bin/helix-screen"
    chmod +x "$HOST_MOD_CHROOT$INSTALL_DIR/bin/helix-screen"
    touch "$RUNNING"
    stop_service "ad5m"

    run start_service "ad5m"

    [ "$status" -eq 0 ] || fail "start_service failed: $output"
    [ ! -s "$CALLS" ] || fail "started the adopted root through the chroot: $(cat "$CALLS")"
}

# Carry-item 2: a normal install on a mod host warns

@test "a standalone install on a mod host warns that the mod owns the service, and proceeds" {
    local way want
    for way in --standalone INSTALL_DIR; do
        echo "row: $way"
        HELIX_MOD_PAYLOAD="" STANDALONE_INSTALL=""
        want="picks the root, not the contract"
        if [ "$way" = --standalone ]; then
            parse_installer_args --standalone
            mod_payload_autodetect
            [ -z "$HELIX_MOD_PAYLOAD" ] || fail "--standalone armed the payload contract"
            want="--standalone"
        fi
        INSTALL_DIR="$SANDBOX/usr/data/helixscreen"
        run mod_payload_mode_block
        [ "$status" -eq 0 ] || fail "row: $way: refused: $output"
        contains "owns the UI service" "$output"
        contains "not be started automatically" "$output"
        contains "$want" "$output"
        [[ "$output" != *"Refusing"* && "$output" != *"OTA"* ]] || fail "row: $way: $output"
    done
}

# Carry-item 3: the flag is the only setter of HELIX_MOD_PAYLOAD

@test "a stale HELIX_MOD_PAYLOAD in the environment never arms the destruct exemption" {
    export WORKTREE_ROOT
    run env HELIX_MOD_PAYLOAD=1 bash -c '
        unset _HELIX_HOST_PROFILE_SOURCED
        cd "$WORKTREE_ROOT" || exit 9
        . scripts/lib/installer/host_profile.sh
        [ -z "$HELIX_MOD_PAYLOAD" ]'
    [ "$status" -eq 0 ] \
        || fail "an environment HELIX_MOD_PAYLOAD=1 survived the source-time scrub"
}

# Auto-detect steer (2026-08-31, Preston): a bare install on a mod host IS a
# payload install. The flags are overrides: --standalone escapes back to a
# self-managed install, --payload-root overrides where. --auto-update and the
# old --mod-payload spellings stay accepted.

@test "autodetect: --standalone keeps a mod host on the self-managed install" {
    HELIX_MOD_PAYLOAD=""
    STANDALONE_INSTALL=1
    mod_payload_autodetect
    [ -z "$HELIX_MOD_PAYLOAD" ] \
        || fail "--standalone still armed the payload contract"

    # And the self-managed install lands on the platform default, not the
    # mod's payload tree (set_install_paths must stand down too). No env
    # INSTALL_DIR: platform.sh captured one at source time from setup().
    HELIX_MOD_PAYLOAD=""
    HOST_INSTALL_ROOT="$(dirname "$MOD_ROOT")/mod_data/helixscreen"
    _USER_INSTALL_DIR=""
    detect_tmp_dir() { TMP_DIR="$BATS_TEST_TMPDIR/tmp"; }
    set_install_paths "ad5x" "forge_x"
    [ "$INSTALL_DIR" = "/srv/helixscreen" ] \
        || fail "standalone INSTALL_DIR='$INSTALL_DIR' (want the platform default)"
}

# The mod starts every S* in the chroot's /etc/init.d, so a payload service lands
# there with the platform's S-number; --standalone keeps the host path.
@test "the init script path follows the payload contract on a mod host" {
    detect_tmp_dir() { TMP_DIR="$BATS_TEST_TMPDIR/tmp"; }
    local name payload standalone platform want
    while IFS='|' read -r name payload standalone platform want; do
        HELIX_MOD_PAYLOAD="$payload" STANDALONE_INSTALL="$standalone" _USER_INSTALL_DIR=""
        HOST_INSTALL_ROOT="$(dirname "$MOD_ROOT")/mod_data/helixscreen"
        INSTALL_DIR="$HOST_INSTALL_ROOT"
        HOST_MOD_CHROOT="$SANDBOX/data/.mod/.forge-x"
        set_install_paths "$platform" "forge_x"
        want=${want/CHROOT/$HOST_MOD_CHROOT}
        [ "$INIT_SCRIPT_DEST" = "$want" ] || fail "row: $name: '$INIT_SCRIPT_DEST', want '$want'"
    done <<'ROWS'
ad5x payload|1||ad5x|CHROOT/etc/init.d/S80helixscreen
ad5m payload|1||ad5m|CHROOT/etc/init.d/S90helixscreen
standalone||1|ad5m|/etc/init.d/S90helixscreen
ROWS
}

@test "autodetect: a ZMOD-shape host (no probed mod tree) never arms" {
    # The probe does not recognize ZMOD trees, so HOST_MOD_ROOT stays empty
    # there and the pre-Task-5 flow must be unchanged: no payload mode, and
    # the mod-owned guard still refuses a direct hit on a canonical mod path.
    HOST_MOD_ROOT=""
    HOST_SERVICE_MECHANISM="systemd"
    HELIX_MOD_PAYLOAD=""
    STANDALONE_INSTALL=""
    mod_payload_autodetect
    [ -z "$HELIX_MOD_PAYLOAD" ] || fail "armed the payload contract without a probed mod"

    # The refusal rides set_install_paths' install-dir gate (the operator's
    # INSTALL_DIR override takes the pi branch on an unprobed host); the
    # canonical /usr/data/.mod root counts even without a probe.
    HOST_MOD_ROOT=""
    HOST_MOD_CHROOT=""
    HOST_INSTALL_ROOT=""
    _USER_INSTALL_DIR="/usr/data/.mod/.zmod/srv/helixscreen"
    detect_tmp_dir() { TMP_DIR="$BATS_TEST_TMPDIR/tmp"; }
    run set_install_paths "pi"
    [ "$status" -ne 0 ]
    [[ "$output" == *"refusing"* ]]
}

@test "the name gate still refuses the mod tree itself as a payload root" {
    # Blast-radius re-check under auto-arming: pointing --payload-root at the
    # mod's git tree root (not our payload dir inside it) must be refused by
    # the name gate - the exemption never licenses an unnamed directory.
    HELIX_MOD_PAYLOAD=""
    STANDALONE_INSTALL=""
    MOD_PAYLOAD_ROOT="$MOD_ROOT"
    mod_payload_autodetect
    [ "$HELIX_MOD_PAYLOAD" = "1" ] || fail "setup: autodetect did not arm"
    INSTALL_DIR="$HOST_INSTALL_ROOT"

    run mod_payload_mode_block
    [ "$status" -ne 0 ] || fail "the mod tree itself was accepted as a payload root"
    [[ "$output" == *"Refusing"* ]]
}

@test "parse_installer_args: the override flags and a deprecated alias" {
    parse_installer_args --standalone --auto-update > "$BATS_TEST_TMPDIR/parse0.out" 2>&1
    [ "$STANDALONE_INSTALL" = "1" ] || fail "--standalone not captured"
    grep -q "no longer needed" "$BATS_TEST_TMPDIR/parse0.out" \
        || fail "--auto-update is not reported as a no-op"
    parse_installer_args --payload-root /usr/data/helixscreen
    [ "$MOD_PAYLOAD_ROOT" = "/usr/data/helixscreen" ] \
        || fail "--payload-root not captured: '$MOD_PAYLOAD_ROOT'"
    # Direct calls with redirected output: run would swallow the variables.
    STANDALONE_INSTALL=""
    parse_installer_args --no-mod-payload > "$BATS_TEST_TMPDIR/parse1.out" 2>&1
    [ "$STANDALONE_INSTALL" = "1" ] || fail "--no-mod-payload alias not applied"
    grep -q "deprecated" "$BATS_TEST_TMPDIR/parse1.out"
}

@test "parse_installer_args: --payload-root cannot be combined with --standalone" {
    run parse_installer_args --standalone --payload-root /usr/data/helixscreen
    [ "$status" -ne 0 ]
    [[ "$output" == *"cannot be combined with --standalone"* ]]
}

# Carry-item 4: detect_tmp_dir never auto-stages inside the mod tree

@test "detect_tmp_dir never stages inside the mod tree, sibling or preferred" {
    HELIX_MOD_PAYLOAD=1
    mkdir -p "$MOD_ROOT/.bin" "$SANDBOX/opt"
    export HOME="$BATS_TEST_TMPDIR/home"
    mkdir -p "$HOME"
    local name dir preferred
    for name in sibling preferred; do
        dir="$HOST_INSTALL_ROOT" preferred=""
        [ "$name" = sibling ] || { dir="$SANDBOX/opt/helixscreen"; preferred="$MOD_ROOT/helixscreen-install"; }
        INSTALL_DIR="$dir" TMP_DIR_PREFERRED="$preferred" TMP_DIR=""
        detect_tmp_dir
        [ -n "$TMP_DIR" ] || fail "row: $name: no scratch dir was selected"
        case "$TMP_DIR" in
            "$MOD_ROOT"|"$MOD_ROOT"/*) fail "row: $name: staged inside the mod tree: $TMP_DIR" ;;
        esac
    done
}

# Carry-item 5: the LOG_LEVEL migration is keyed on the host capability

@test "a mod-host operator env is never LOG_LEVEL-migrated, even when the payload ships no env" {
    # The normal-path extract at an operator-chosen root on a mod host: the
    # archive ships no env, so PAYLOAD_ENV_PRESERVED stays 0 - the migration
    # must still not fire, because the HOST is mod-managed.
    HOST_SERVICE_MECHANISM="mod-managed"
    HELIX_MOD_PAYLOAD=""
    INSTALL_DIR="$SANDBOX/usr/data/helixscreen"
    mkdir -p "$INSTALL_DIR/bin" "$INSTALL_DIR/config"
    create_fake_mips_elf "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    printf 'HELIX_LOG_LEVEL=info\n' > "$INSTALL_DIR/config/helixscreen.env"
    create_payload_tarball no-env

    extract_release "ad5x"

    grep -q '^HELIX_LOG_LEVEL=info$' "$INSTALL_DIR/config/helixscreen.env" \
        || fail "the one-time migration rewrote the operator env on a mod host"
}

# Controls: the plain-host behavior each gate must not disturb

# the payload root is recorded for the uninstaller
#
# --payload-root can land the payload outside the probed default (the
# OTA-durable seam), so the install must leave a note of where it actually
# went -- otherwise an armed uninstall later removes the probed default while
# the real payload sits where the operator put it.

# R2a/R2b: every uninstall entry point resolves the payload root the same way
#
# install.sh --uninstall auto-arms on a mod host and swept via
# helix_install_dirs_for_run, which resolved from probe/flag only — a
# custom-root install removed the probed default there while the recorded
# root (and its -repo) survived, and the record went stale. The sweep and the
# standalone arm now share one resolver (flag > recorded root > probed
# default) whose name gate refuses anything that is not recognisably ours.

@test "a payload root that fails the name gate never enters the sweep list" {
    # The sweep's rm -rf must never see a root that is not recognisably ours,
    # whichever of the three tiers produced it.
    HELIX_MOD_PAYLOAD=1
    MOD_PAYLOAD_ROOT="$SANDBOX/usr/data"
    mkdir -p "$SANDBOX/usr/data"

    local dirs
    dirs=$(helix_install_dirs_for_run 2>/dev/null)

    case " $dirs " in
        *" $SANDBOX/usr/data "*) fail "an ungated root entered the sweep list";;
    esac
    [ -d "$SANDBOX/usr/data" ]
}

# R3: --clean is not a terminating removal - it must not orphan the record
#
# install.sh --clean runs record_payload_root_if_payload FIRST (which records
# the resolved payload root), then clean_old_installation sweeps, then CONTINUES
# into a fresh install that never re-records. Consuming the record on the
# clean step (round 2's addition) left the fresh payload unrecorded, so a
# later FLAGLESS armed uninstall swept the probed default instead - R2a's
# exact shape via a different path. The record is consumed only by
# terminating removals: uninstall() and the standalone arm.

@test "an armed --clean --payload-root does not orphan the record a later flagless uninstall needs" {

    install_sudo_rm_shim "$SANDBOX"

    ASSUME_YES=true
    HELIX_MOD_PAYLOAD=1
    STANDALONE_INSTALL=""
    local custom="$SANDBOX/usr/data/helixscreen-custom"
    mkdir -p "$custom/bin" "$SANDBOX/usr/data/config/mod_data"
    printf '#!/bin/sh\n' > "$custom/bin/helix-screen"
    MOD_PAYLOAD_ROOT="$custom"
    INSTALL_DIR="$custom"

    # install.sh main() order: the mode block, the record, then the clean.
    mod_payload_mode_block >/dev/null 2>&1
    record_payload_root_if_payload >/dev/null 2>&1
    [ "$(cat "$SANDBOX/usr/data/config/mod_data/helixscreen_payload_root")" = "$custom" ] \
        || fail "setup: the mode block did not record the payload root"

    clean_old_installation ad5x >/dev/null 2>&1

    # --clean continues into a fresh install at the same root (no re-record).
    mkdir -p "$custom/bin"
    printf '#!/bin/sh\n' > "$custom/bin/helix-screen"

    # Later, a FLAGLESS armed run: set_install_paths resolved the probed
    # default, so only the record can still answer CUSTOM.
    MOD_PAYLOAD_ROOT=""
    HOST_PAYLOAD_ROOT=""
    INSTALL_DIR="$HOST_INSTALL_ROOT"

    local dirs
    dirs=$(helix_install_dirs_for_run)

    case " $dirs " in
        *" $custom "*) ;;
        *) fail "the recorded root is not resolved after an armed --clean";;
    esac
    case " $dirs " in
        *" $HOST_INSTALL_ROOT "*) fail "the sweep fell back to the probed default";;
    esac
}

# A1: the payload auto-arm is scoped to the verified host shape
#
# Both Forge-X layouts carry the mod's Buildroot chroot beside its tree (each
# board's own DATA_MNT: /usr/data on the AD5X, /data on the AD5M), so the arm
# gate - tree AND chroot - now covers both rigs. What it still excludes is a
# tree WITHOUT its chroot: a mod mid-install or half-removed, whose payload
# root nothing can run. That shape keeps its pre-payload contract: no
# auto-arm, no relocation to the mod tree, the platform's own root and
# service stand. The payload contract there is explicit-only (--payload-root).

# Only a mod tree with its chroot arms the payload contract: a half-installed
# host must not claim a payload root a bare install would relocate to.
@test "autodetect arms the payload contract only for a mod tree with its chroot" {
    local name machine tree chroot make_chroot armed
    while IFS='|' read -r name machine tree chroot make_chroot armed; do
        rm -rf "$SANDBOX/usr/data/.mod" "$SANDBOX/data" "$SANDBOX/opt/config"
        mkdir -p "$SANDBOX/$tree/.shell"
        touch "$SANDBOX/$tree/.shell/platform.sh"
        [ -z "$make_chroot" ] || mkdir -p "$SANDBOX/$chroot/usr/bin"
        export HELIX_MOD_TREE_CANDIDATES="$SANDBOX/$tree"
        export HELIX_MOD_CHROOT_CANDIDATES="$SANDBOX/$chroot"
        eval "uname() { echo $machine; }"
        export -f uname
        # The probe owns these answers; drop the setup's hand-set ones.
        unset HOST_MOD_ROOT HOST_MOD_CHROOT HOST_CHROOT_STATE HOST_SERVICE_MECHANISM \
              HOST_INSTALL_ROOT HOST_CONFIG_DIR HOST_MOONRAKER_USER_CONF \
              HOST_PLATFORM_HOOK_KEY HOST_OWNS_COMPETING_UIS
        host_profile_probe
        [ "$HOST_MOD_ROOT" = "$SANDBOX/$tree" ] || fail "row: $name: mod tree '$HOST_MOD_ROOT'"
        STANDALONE_INSTALL="" MOD_PAYLOAD_ROOT="" HELIX_MOD_PAYLOAD=""
        mod_payload_autodetect
        [ "$HELIX_MOD_PAYLOAD" = "$armed" ] || fail "row: $name: armed='$HELIX_MOD_PAYLOAD'"
        [ -n "$armed" ] || [ -z "$HOST_INSTALL_ROOT" ] || fail "row: $name: claimed a payload root"
        [ "$name" != "AD5M Forge-X" ] || [ "$HOST_PLATFORM_HOOK_KEY" = ad5m-forgex ] || fail "row: $name: hook key"
    done <<'ROWS'
tree, no chroot|mips|usr/data/config/mod|usr/data/.mod/.forge-x||
AD5M Forge-X|armv7l|opt/config/mod|data/.mod/.forge-x|yes|1
AD5X Forge-X|mips|usr/data/config/mod|usr/data/.mod/.forge-x|yes|1
ROWS
}

# The legacy AD5M population gets adopt-or-warn, never silence
#
# Before the payload contract, our installer put ad5m+forge_x hosts at
# /opt/helixscreen with an S90helixscreen service. A payload install that
# silently relocated to the mod's default root would strand that install
# (A1's no-silent-conversion rule), so the armed install offers to ADOPT the
# legacy root - a payload root outside the mod's git tree, which is also the
# OTA-durable answer - and a declined or unanswerable offer proceeds at the
# mod default with the exact manual migration commands. The installer never
# deletes the legacy root or touches its service: the commands are printed
# for the operator.

# The legacy half of the genuinely-AD5M rig state, pinned like the setup's
# other HOST_* answers (the probe owns the real ones; these tests exercise
# the mode block's policy on top of them).
seed_legacy_install() {
    HOST_LEGACY_INSTALL_ROOT="$SANDBOX/opt/helixscreen"
    HOST_LEGACY_INIT_SCRIPT="$SANDBOX/etc/init.d/S90helixscreen"
    mkdir -p "$HOST_LEGACY_INSTALL_ROOT/bin" "$SANDBOX/etc/init.d"
    printf '#!/bin/sh\nexec /opt/helixscreen/bin/helix-launcher.sh\n' \
        > "$HOST_LEGACY_INIT_SCRIPT"
    chmod +x "$HOST_LEGACY_INIT_SCRIPT"
    printf 'LEGACY\n' > "$HOST_LEGACY_INSTALL_ROOT/bin/helix-screen"
}

# Adopting the legacy root is a choice the record keeps. The legacy service is
# that root's only boot path, so it is kept until an armed uninstall removes the
# root, and the user removes it: we never touch it.
@test "an adopted legacy root keeps its service, resumes unasked, and uninstall names the stale service" {
    HELIX_MOD_PAYLOAD=1
    MOD_PAYLOAD_ROOT=""
    STANDALONE_INSTALL=""
    uninstall_mode=false
    seed_legacy_install
    payload_legacy_prompt_adopt() { return 0; }
    run mod_payload_mode_block
    contains "Keeping the standalone service $HOST_LEGACY_INIT_SCRIPT" "$output"
    lacks "rm $HOST_LEGACY_INIT_SCRIPT" "$output"

    mod_payload_mode_block
    record_payload_root_if_payload
    [ "$INSTALL_DIR" = "$HOST_LEGACY_INSTALL_ROOT" ] || fail "INSTALL_DIR='$INSTALL_DIR': the adopt did not take"
    [ "$(cat "$(host_payload_root_record)")" = "$HOST_LEGACY_INSTALL_ROOT" ] || fail "record not written"
    [ -x "$HOST_LEGACY_INIT_SCRIPT" ] || fail "the installer disabled the standalone service itself"
    [ -f "$HOST_LEGACY_INSTALL_ROOT/bin/helix-screen" ] || fail "the installer deleted the legacy root itself"

    # A later run resumes the recorded root without asking.
    INSTALL_DIR="$HOST_INSTALL_ROOT"
    payload_legacy_prompt_adopt() { return 1; }
    mod_payload_mode_block
    [ "$INSTALL_DIR" = "$HOST_LEGACY_INSTALL_ROOT" ] || fail "INSTALL_DIR='$INSTALL_DIR': the adopt was not resumed"

    run uninstall_mod_payload
    [ "$status" -eq 0 ] || fail "the armed uninstall failed: $output"
    [ ! -d "$INSTALL_DIR" ] || fail "the adopted root survived its armed uninstall"
    contains "rm $HOST_LEGACY_INIT_SCRIPT" "$output"
    [ -x "$HOST_LEGACY_INIT_SCRIPT" ] || fail "the uninstall removed the service itself"
}

@test "legacy adopt: the stanza and the service name the adopted root, not the default's chroot spelling" {
    # set_install_paths resolved the in-chroot spelling for the mod's default
    # root before the adopt moved INSTALL_DIR; a prior payload install there
    # makes that spelling resolve.
    updatable_payload
    moonraker_reads supported
    MOD_PAYLOAD_ROOT=""
    STANDALONE_INSTALL=""
    uninstall_mode=false
    seed_legacy_install
    payload_legacy_prompt_adopt() { return 0; }

    mod_payload_mode_block >/dev/null 2>&1

    [ "$INSTALL_DIR" = "$HOST_LEGACY_INSTALL_ROOT" ] || fail "setup: the adopt did not take"
    [ "$(update_manager_path)" = "$HOST_LEGACY_INSTALL_ROOT" ] \
        || fail "path: would name '$(update_manager_path)'"
    run configure_moonraker_updates "ad5m"
    refute_grep 'update_manager helixscreen' "$HOST_MOONRAKER_USER_CONF"
    [[ "$output" == *"cannot reach"* ]] || fail "the adopted root was not refused: $output"

    INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/S90helixscreen"
    printf 'DAEMON_DIR="/opt/helixscreen"\nHELIX_PD_HELIX=""\n' > "$INIT_SCRIPT_DEST"
    _set_init_script_daemon_dir
    grep -qx "DAEMON_DIR=\"$HOST_LEGACY_INSTALL_ROOT\"" "$INIT_SCRIPT_DEST" \
        || fail "the S90 boots $(grep '^DAEMON_DIR=' "$INIT_SCRIPT_DEST")"
}

@test "legacy decline: the payload stays at the mod default and the warning names both roots" {
    HELIX_MOD_PAYLOAD=1
    MOD_PAYLOAD_ROOT=""
    STANDALONE_INSTALL=""
    uninstall_mode=false
    seed_legacy_install
    # No prompt override: bats has no terminal to ask (helpers.bash points
    # HELIX_TTY_DEVICE at nothing), so the REAL prompt must decline - the
    # unattended path this offer has to survive.

    mod_payload_mode_block

    [ "$INSTALL_DIR" = "$HOST_INSTALL_ROOT" ] \
        || fail "INSTALL_DIR='$INSTALL_DIR' - a declined offer must keep the mod default"
    [ -d "$HOST_LEGACY_INSTALL_ROOT" ] \
        || fail "the legacy root was deleted on the way past"
    [ -x "$HOST_LEGACY_INIT_SCRIPT" ] \
        || fail "the standalone service was touched without an adopt"

    run mod_payload_mode_block
    grep -q "$HOST_LEGACY_INSTALL_ROOT" <<< "$output" \
        || fail "the warning does not name the legacy root"
    grep -q "$HOST_INSTALL_ROOT" <<< "$output" \
        || fail "the warning does not name the mod default root"
    grep -q "rm $HOST_LEGACY_INIT_SCRIPT" <<< "$output" \
        || fail "no command to remove the standalone service"
    grep -q "rm -rf $HOST_LEGACY_INSTALL_ROOT" <<< "$output" \
        || fail "no command to remove the legacy root"
    grep -q -- "--payload-root $HOST_LEGACY_INSTALL_ROOT" <<< "$output" \
        || fail "no explicit-adopt escape hatch named"
}

# A3: --clean must sweep the RECORDED root, not just this run's
#
# The mode block re-records THIS run's root before the clean sweep resolves,
# so a custom root recorded by the previous install was never swept - the
# full payload (and its update_manager stanza) survived a mode whose contract
# is "remove old installation completely".

@test "--clean sweeps the previously recorded custom root, not just the re-recorded default" {
    install_sudo_rm_shim "$SANDBOX"
    ASSUME_YES=true
    HELIX_MOD_PAYLOAD=1
    local custom="$SANDBOX/usr/data/helixscreen-custom"
    mkdir -p "$custom/bin" "$custom-repo" \
             "$SANDBOX/usr/data/config/mod_data" "$HOST_INSTALL_ROOT"
    printf '#!/bin/sh\n' > "$custom/bin/helix-screen"
    printf 'clone\n' > "$custom-repo/HEAD"
    printf '%s\n' "$custom" > "$SANDBOX/usr/data/config/mod_data/helixscreen_payload_root"
    printf '[authorization]\n[update_manager helixscreen]\ntype: web\n' \
        > "$HOST_MOONRAKER_USER_CONF"
    INSTALL_DIR="$HOST_INSTALL_ROOT"

    mod_payload_mode_block >/dev/null 2>&1
    record_payload_root_if_payload >/dev/null 2>&1
    [ "$(cat "$SANDBOX/usr/data/config/mod_data/helixscreen_payload_root")" = "$HOST_INSTALL_ROOT" ] \
        || fail "setup: the mode block did not re-record this run's root"

    clean_old_installation ad5x >/dev/null 2>&1

    [ ! -d "$custom" ] \
        || fail "the previously recorded custom root survived --clean"
    [ ! -d "$custom-repo" ] \
        || fail "the previously recorded root's updater clone survived --clean"
    ! grep -q 'update_manager helixscreen' "$HOST_MOONRAKER_USER_CONF" \
        || fail "the custom root's update_manager stanza survived --clean"
}

# A payload root inside the mod's tree is never armed
#
# A Moonraker update replaces the whole root, and inside the mod's tree only
# the mod's OTA may do that. host_refuse_mod_owned exempts the payload, so the
# refusal is payload_updater_blocker's.

# The --help copy states the AD5M truth
#
# The AD5M Forge-X shape is auto-detected, so --help must not say "On an
# AD5M Forge-X host the payload contract is not auto-detected". The copy must say both rigs auto-detect and that a
# legacy standalone install is offered adoption, not silent relocation.

# The service lives in the mod's chroot and starts at boot, so host service
# manager advice is wrong, and an update replaces the tree that holds any log.
@test "payload-mode summary says how to start the service and names no host service manager" {
    seed_payload_root
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/plan.sh"
    INIT_SCRIPT_DEST="/data/.mod/.forge-x/etc/init.d/S90helixscreen"
    run print_summary v1.2.3
    [ "$status" -eq 0 ]
    contains "Reboot" "$output"
    lacks "is running" "$output"
    contains "$INIT_SCRIPT_DEST" "$output"
    contains "launcher.log" "$output"
    lacks "${INSTALL_DIR}/logs/launcher.log" "$output"
    lacks "systemctl" "$output"
    lacks "service helixscreen" "$output"
}

@test "a chroot without ldd does not abort the install (advisory check stays advisory)" {
    # Found on the AD5M rig: the 1.4.2 Buildroot chroot ships no ldd, the
    # substitution exited 127, and set -e killed the installer after every
    # real step had succeeded. The chroot ldd probe is warn-class by design.
    seed_payload_root
    mkdir -p "$HOST_MOD_CHROOT/usr/bin"
    # The candidate loop tests [ -f "$chroot_dir$cand" ]: the binary must
    # exist INSIDE the chroot-prefixed path or the loop continues past the
    # guarded line and the test passes vacuously.
    mkdir -p "$HOST_MOD_CHROOT$INSTALL_DIR/bin"
    cp "$INSTALL_DIR/bin/helix-screen" "$HOST_MOD_CHROOT$INSTALL_DIR/bin/helix-screen"
    # A chroot command that fails like a missing in-chroot ldd (127, empty).
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/chroot" <<'STUB'
#!/bin/sh
exit 127
STUB
    chmod +x "$BATS_TEST_TMPDIR/bin/chroot"
    # The real-world kill was the BUNDLE's set -e: the assignment inherited
    # the substitution's 127 and aborted main(). bats' run captures status
    # without -e, so the test must replay the production shell discipline.
    run env PATH="$BATS_TEST_TMPDIR/bin:$PATH" sh -eu -c '
        log_warn() { echo "WARN: $*"; }
        log_success() { echo "OK: $*"; }
        unset _HELIX_REQUIREMENTS_SOURCED
        . "$1/scripts/lib/installer/requirements.sh"
        _verify_binary_deps_via_chroot "$2" "$3"
        echo SURVIVED-SET-E
    ' _ "$WORKTREE_ROOT" "$HOST_MOD_CHROOT" "$INSTALL_DIR/bin/helix-screen"
    [ "$status" -eq 0 ]
    contains "SURVIVED-SET-E" "$output"
    [[ "$output" == *"cannot be dependency-checked"* ]]
}

# One mod tree, two host paths, only one bound into the chroot. An unresolved
# spelling must warn: the init script would cd into nothing and exit 0.
@test "chroot daemon dir is the spelling of the root that the chroot binds" {
    export HELIX_MOD_TREE_CANDIDATES="$SANDBOX/usr/data/config/mod $SANDBOX/opt/config/mod"
    local name tree root bound want
    while IFS='|' read -r name tree root bound want; do
        HOST_MOD_ROOT="$SANDBOX/$tree"
        HOST_MOD_CHROOT="$SANDBOX/chroot"
        INSTALL_DIR="$SANDBOX/$root"
        HELIX_CHROOT_DAEMON_DIR=""
        rm -rf "$HOST_MOD_CHROOT"
        mkdir -p "$HOST_MOD_CHROOT"
        [ -z "$bound" ] || mkdir -p "${HOST_MOD_CHROOT}${SANDBOX}/$bound"
        run resolve_chroot_daemon_dir
        [ "$status" -eq 0 ] || fail "row: $name: status $status"
        [ -n "$want" ] || { [[ "$output" == *"resolves inside"* ]] || fail "row: $name: no warning: $output"; }
        resolve_chroot_daemon_dir >/dev/null
        [ "$HELIX_CHROOT_DAEMON_DIR" = "${want:+$SANDBOX/$want}" ] || fail "row: $name: '$HELIX_CHROOT_DAEMON_DIR'"
    done <<'ROWS'
resolves as is|opt/config/mod|opt/config/mod/.bin/helixscreen|opt/config/mod/.bin/helixscreen|opt/config/mod/.bin/helixscreen
bound spelling|usr/data/config/mod|usr/data/config/mod/.bin/helixscreen|opt/config/mod/.bin/helixscreen|opt/config/mod/.bin/helixscreen
mod_data sibling|usr/data/config/mod|usr/data/config/mod_data/helixscreen|opt/config/mod_data/helixscreen|opt/config/mod_data/helixscreen
nothing bound|usr/data/config/mod|usr/data/config/mod/.bin/helixscreen||
ROWS
}
