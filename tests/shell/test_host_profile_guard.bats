#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The mod-owned-path guard (lib/installer/host_profile.sh).
#
# On a host whose firmware is a mod that owns a tree of its own (Forge-X /
# Z-Mod: git checkout at /usr/data/config/mod, chroots under /usr/data/.mod),
# the installer must never mv, rm -rf, or arm Moonraker's NetDeploy against
# anything under that tree. Those paths are managed by the mod; tearing into
# them from the standalone installer leaves a printer that cannot boot its UI.
# The one exception is --mod-payload (HELIX_MOD_PAYLOAD=1), whose contract is
# an in-place payload update inside the mod's own layout.
#
# The probe's candidate roots are env-overridable for the same reason
# clean_helix_state_dirs' are (HELIX_STATE_VAR_LIB): tests redirect them at a
# sandbox instead of touching the real /usr/data.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    install_gnu_stat_shim

    SANDBOX="$BATS_TEST_TMPDIR/root"
    mkdir -p "$SANDBOX/usr/data/config/mod/.shell" "$SANDBOX/usr/data/.mod/.forge-x"
    touch "$SANDBOX/usr/data/config/mod/.shell/platform.sh"

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED \
          _HELIX_PLATFORM_SOURCED _HELIX_RELEASE_SOURCED _HELIX_MOONRAKER_SOURCED
    export SUDO=""
    export HELIX_MOD_PAYLOAD=""

    # Production module order (bundle-installer.sh): common.sh first (logging),
    # then host_profile.sh, then the consumers under test. platform.sh carries
    # set_install_paths/detect_tmp_dir, whose gates own the mod-owned refusal
    # since it was hoisted out of common.sh's validators.
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    # helix_print_conf.sh before moonraker.sh, as bundled: the [include] parse
    # and running_moonraker_root that mod_user_moonraker_conf calls.
    unset _HELIX_PRINT_CONF_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"

    # Capture log output so refusal messages are assertable. Must come AFTER
    # common.sh, which defines the real (stderr + ANSI) implementations.
    log_info()    { echo "INFO: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_error()   { echo "ERROR: $*"; }
    log_success() { echo "OK: $*"; }
    export -f log_info log_warn log_error log_success
}

# Point the probe's candidate lists at the sandbox.
sandbox_candidates() {
    export HELIX_MOD_TREE_CANDIDATES="$SANDBOX/usr/data/config/mod"
    export HELIX_MOD_CHROOT_CANDIDATES="$SANDBOX/usr/data/.mod/.forge-x"
}

# ff5m is one mod on both Adventurer boards: AD5X at /usr/data (mips), AD5M at
# /opt/config/mod with its chroot under /data. Upstream ships .shell/common.sh,
# the AD5X port fork .shell/platform.sh. The descriptor picks its block by
# uname, so the probe answers key on the rig's architecture.
@test "host_profile_probe: each host shape gets its own answers" {
    local name arch tree chroot marker root want
    while read -r name arch tree chroot marker; do
        root="$BATS_TEST_TMPDIR/$name"
        mkdir -p "$root"
        export HELIX_MOD_TREE_CANDIDATES="$root/$tree"
        export HELIX_MOD_CHROOT_CANDIDATES="$root/$chroot"
        [ "$marker" = - ] || { mkdir -p "$root/$tree/.shell" && touch "$root/$tree/.shell/$marker"; }
        [ "$name" = nochroot ] || [ "$name" = nomod ] || mkdir -p "$root/$chroot/usr/bin"
        eval "uname() { echo $arch; }"
        export -f uname
        host_profile_probe

        case "$name" in
            ad5x*) want="$root/$tree|$root/$chroot|outside:$root/$chroot|mod-managed|1|ad5x-forgex" ;;
            ad5m*) want="$root/$tree|$root/$chroot|outside:$root/$chroot|mod-managed|1|ad5m-forgex" ;;
            nochroot) want="$root/$tree||none|systemd|0|" ;;
            nomod) want="||none|systemd|0|" ;;
        esac
        local got="$HOST_MOD_ROOT|$HOST_MOD_CHROOT|$HOST_CHROOT_STATE|$HOST_SERVICE_MECHANISM|$HOST_OWNS_COMPETING_UIS|"
        case "$name" in ad5*) got="$got$HOST_PLATFORM_HOOK_KEY" ;; esac
        [ "$got" = "$want" ] || fail "$name: [$got], want [$want]"

        case "$name" in
            ad5*)
                # The payload root is a sibling of the mod's git tree, never
                # inside it: Forge-X's OTA runs git clean -fd over the tree.
                [ "$HOST_INSTALL_ROOT" = "$(dirname "$root/$tree")/mod_data/helixscreen" ] ||
                    fail "$name: HOST_INSTALL_ROOT='$HOST_INSTALL_ROOT'"
                [ "$HOST_CONFIG_DIR" = "$HOST_INSTALL_ROOT/config" ] || fail "$name: config '$HOST_CONFIG_DIR'"
                ! host_path_is_mod_owned "$HOST_INSTALL_ROOT" || fail "$name: payload root read as mod-owned"
                host_path_is_mod_owned "$root/$tree/.bin/helixscreen" || fail "$name: tree not owned"
                ;;
            *) [ -z "$HOST_INSTALL_ROOT" ] || fail "$name: claimed a payload root" ;;
        esac
    done <<'EOF'
ad5x mips usr/data/config/mod usr/data/.mod/.forge-x platform.sh
ad5m-fork armv7l opt/config/mod data/.mod/.forge-x platform.sh
ad5m-upstream armv7l opt/config/mod data/.mod/.forge-x common.sh
nochroot mips usr/data/config/mod usr/data/.mod/.forge-x platform.sh
nomod mips no/mod/here no/chroot/here -
EOF
}

# The genuinely-AD5M Forge-X sandbox: the AD5M block of the mod's own
# descriptor (ff5m .shell/platform.sh) puts MOD_ROOT at /opt/config/mod and
# DATA_MNT at /data, so the mod's Buildroot chroot - one derivation off
# DATA_MNT, the same rule the AD5X's /usr/data/.mod/.forge-x follows - is
# /data/.mod/.forge-x. The descriptor selects its block by uname (mips ->
# AD5X, everything else -> AD5M), which is why these tests shadow uname: the
# probe answers must key on the rig's architecture, not on the test host's.
ad5m_sandbox() {
    mkdir -p "$SANDBOX/opt/config/mod/.shell" "$SANDBOX/data/.mod/.forge-x/usr/bin"
    touch "$SANDBOX/opt/config/mod/.shell/platform.sh"
    export HELIX_MOD_TREE_CANDIDATES="$SANDBOX/opt/config/mod"
    export HELIX_MOD_CHROOT_CANDIDATES="$SANDBOX/data/.mod/.forge-x"
}

@test "host_profile_probe: a legacy standalone root is answered on AD5M only, and only if it exists" {
    # Before the payload contract the installer put ad5m+forge_x hosts at
    # /opt/helixscreen. On the AD5X /opt is the bind of /usr/data, so a
    # directory there is not a standalone install to adopt.
    ad5m_sandbox
    uname() { echo armv7l; }
    export -f uname
    export HELIX_LEGACY_INSTALL_ROOT="$SANDBOX/opt/helixscreen"
    export HELIX_LEGACY_INIT_SCRIPT="$SANDBOX/etc/init.d/S90helixscreen"
    host_profile_probe
    [ -z "$HOST_LEGACY_INSTALL_ROOT" ] || fail "claimed a legacy install with no root on disk"
    mkdir -p "$SANDBOX/opt/helixscreen"
    host_profile_probe
    [ "$HOST_LEGACY_INSTALL_ROOT" = "$SANDBOX/opt/helixscreen" ] || fail "'$HOST_LEGACY_INSTALL_ROOT'"
    [ "$HOST_LEGACY_INIT_SCRIPT" = "$SANDBOX/etc/init.d/S90helixscreen" ] || fail "'$HOST_LEGACY_INIT_SCRIPT'"

    sandbox_candidates
    mkdir -p "$SANDBOX/usr/data/.mod/.forge-x/usr/bin"
    uname() { echo mips; }
    export HELIX_LEGACY_INSTALL_ROOT="$SANDBOX/opt/helixscreen"
    host_profile_probe
    [ "$HOST_PLATFORM_HOOK_KEY" = "ad5x-forgex" ] || fail "setup: not probed as the AD5X rig"
    [ -z "$HOST_LEGACY_INSTALL_ROOT" ] || fail "'$HOST_LEGACY_INSTALL_ROOT' on an AD5X rig"
}

# A mod location is in the probe's default candidates and in
# HOST_CANONICAL_MOD_ROOTS, so it is owned even when the probe finds no marker.
@test "host_path_is_mod_owned: probed and canonical mod paths are owned, links included, others not" {
    mkdir -p "$SANDBOX/usr/data/config/mod/.bin/helixscreen" "$SANDBOX/opt"
    ln -s "$SANDBOX/usr/data/config/mod/.bin/helixscreen" "$SANDBOX/opt/linked"
    local probed want path
    while read -r probed want path; do
        HOST_MOD_ROOT="" HOST_MOD_CHROOT="" HOST_ZMOD_ROOT=""
        [ "$probed" = none ] || { HOST_MOD_ROOT="$SANDBOX/usr/data/config/mod"
            HOST_MOD_CHROOT="$SANDBOX/usr/data/.mod/.forge-x"; }
        if host_path_is_mod_owned "${path/#SANDBOX/$SANDBOX}"; then got=owned; else got=free; fi
        [ "$got" = "$want" ] || fail "$probed $path: $got, want $want"
    done <<'EOF'
probed owned SANDBOX/usr/data/config/mod/.bin/helixscreen
probed owned SANDBOX/usr/data/.mod/.forge-x/anything
probed owned SANDBOX/opt/linked
probed owned /usr/data/.mod/.zmod/srv/helixscreen
probed free SANDBOX/srv/helixscreen
probed free SANDBOX/opt/helixscreen
none free SANDBOX/usr/data/config/mod/.bin/helixscreen
none owned /usr/data/.mod/anything
none owned /usr/data/config/mod/.bin/helixscreen
none owned /opt/config/mod/.bin/exec/logged-real
none owned /data/.mod
none owned /data/.mod/.forge-x/usr/bin/bash
none owned /usr/data/zmod/zmod/moonraker.conf
none owned /usr/data/zmod/moonraker
none free /usr/data/zmodx/helixscreen
none free /usr/data/config/other-mod/.bin/helixscreen
none free /opt/config/not-a-mod/.bin/helixscreen
EOF
    run host_refuse_mod_owned "install into" "/usr/data/zmod/helixscreen"
    [ "$status" -eq 1 ]
    contains "refusing install into on mod-owned path: /usr/data/zmod/helixscreen" "$output"
    # The probe defaults are inline and every sandbox overrides them.
    local profile="$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    grep -q 'usr/data/.mod/.forge-x /usr/data/.mod/.zmod /data/.mod/.forge-x' "$profile" \
        || fail "the AD5M chroot is missing from the probe's default candidates"
    grep -q 'HELIX_ZMOD_TREE_CANDIDATES:-/usr/data/zmod/zmod}' "$profile" \
        || fail "Z-Mod's tree is missing from the probe's default candidates"
}

# The install-dir gate - set_install_paths' final validate (platform.sh)
#
# The mod-owned refusal lives at set_install_paths' final gate, one layer
# above common.sh's name validator: common.sh is the bundle's first module
# and must stay free of later-module calls (the arch review's S2 hoist).
# These tests drive the real flow, not the validator in isolation.

# TMP_DIR is rm -rf'd, so ownership and not just its name gates it.
@test "a mod-owned INSTALL_DIR or TMP_DIR is refused outside the payload contract" {
    mock_command_fail "systemctl"
    mock_command "ps" ""
    mock_command_fail "id"
    HELIX_MOD_PAYLOAD=""
    detect_tmp_dir_real=$(declare -f detect_tmp_dir)
    detect_tmp_dir() { TMP_DIR="/tmp/helixscreen-install"; }

    # No probe: only the canonical roots vouch for the tree.
    HOST_MOD_ROOT="" HOST_MOD_CHROOT="" HOST_INSTALL_ROOT=""
    _USER_INSTALL_DIR="/usr/data/config/mod/.bin/helixscreen"
    run set_install_paths "pi"
    [ "$status" -ne 0 ]
    contains "refusing" "$output"
    contains "--payload-root" "$output"

    sandbox_candidates
    mkdir -p "$SANDBOX/usr/data/.mod/.forge-x/usr/bin"
    host_profile_probe
    _USER_INSTALL_DIR="$SANDBOX/usr/data/config/mod/.bin/helixscreen"
    run set_install_paths "ad5x" "forge_x"
    [ "$status" -ne 0 ]
    contains "refusing" "$output"
    contains "--payload-root" "$output"
    HELIX_MOD_PAYLOAD=1 _USER_INSTALL_DIR=""
    set_install_paths "ad5x" "forge_x"
    [ "$INSTALL_DIR" = "$SANDBOX/usr/data/config/mod_data/helixscreen" ] || fail "INSTALL_DIR='$INSTALL_DIR'"

    eval "$detect_tmp_dir_real"
    HELIX_MOD_PAYLOAD=""
    TMP_DIR="$SANDBOX/usr/data/config/mod/helixscreen-install"
    run detect_tmp_dir
    [ "$status" -ne 0 ]
    contains "refusing" "$output"
    contains "--payload-root" "$output"
    HELIX_MOD_PAYLOAD=1
    detect_tmp_dir
    [ "$TMP_DIR" = "$SANDBOX/usr/data/config/mod/helixscreen-install" ] || fail "payload TMP_DIR='$TMP_DIR'"
}

# release.sh — the update-path destructive sites

@test "the update backup refuses a mod-owned root and swaps our own install aside" {
    HOST_MOD_ROOT="$SANDBOX/usr/data/config/mod"
    INSTALL_DIR="$SANDBOX/usr/data/config/mod/.bin/helixscreen"
    mkdir -p "$INSTALL_DIR/bin"
    run backup_install_dir_for_update
    [ "$status" -ne 0 ]
    contains "refusing" "$output"
    [ -d "$INSTALL_DIR" ]
    [ ! -d "${INSTALL_DIR}.old" ]

    INSTALL_DIR="$SANDBOX/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/bin" "${INSTALL_DIR}.old"
    echo stale > "${INSTALL_DIR}.old/stale-marker"
    echo old > "$INSTALL_DIR/bin/helix-screen"
    backup_install_dir_for_update
    [ "$INSTALL_BACKUP" = "${INSTALL_DIR}.old" ] || fail "INSTALL_BACKUP='$INSTALL_BACKUP'"
    [ -f "${INSTALL_DIR}.old/bin/helix-screen" ]
    [ ! -d "$INSTALL_DIR" ]
    [ ! -f "${INSTALL_DIR}.old/stale-marker" ]
}

# moonraker.sh — the NetDeploy-arming stanza write

@test "the update_manager stanza is refused at a mod-owned install, written for --mod-payload" {
    # type: web makes Moonraker's NetDeploy rmtree() `path:` before extracting.
    HOST_MOD_ROOT="$SANDBOX/usr/data/config/mod"
    INSTALL_DIR="$SANDBOX/usr/data/config/mod/.bin/helixscreen"
    local conf="$BATS_TEST_TMPDIR/moonraker.conf"
    printf '[server]\n' > "$conf"
    run add_update_manager_section "$conf"
    [ "$status" -ne 0 ]
    contains "refusing" "$output"
    refute_grep 'update_manager helixscreen' "$conf"
    [ ! -f "${conf}.bak.helixscreen" ]

    HELIX_MOD_PAYLOAD=1
    add_update_manager_section "$conf"
    grep -q '^\[update_manager helixscreen\]' "$conf"
    grep -q "^path: $INSTALL_DIR\$" "$conf"
}

# uninstall.sh sweeps — mod-owned entries are skipped, not rm -rf'd

@test "every HELIX_INSTALL_DIRS sweep skips mod-owned paths" {
    # The sweeps live inline inside uninstall() / clean_old_installation() and
    # the uninstaller bundle's generated remove_installation() — too entangled
    # to drive whole, so the skip is pinned by shape: each loop over
    # HELIX_INSTALL_DIRS must route its rm -rf behind the blocked test.
    # The test functions themselves are covered behaviorally above.
    local n

    n=$(grep -c 'host_mod_destruct_blocked "$install_dir"' \
        "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh")
    [ "$n" -eq 2 ] || fail "uninstall.sh carries $n skip guards (want 2: uninstall + clean_old_installation)"

    n=$(grep -c 'host_mod_destruct_blocked "$install_dir"' \
        "$WORKTREE_ROOT/scripts/bundle-uninstaller.sh")
    [ "$n" -eq 1 ] || fail "bundle-uninstaller.sh carries $n skip guards (want 1: remove_installation)"
}

# Z-Mod's AD5X layout: the git tree at /usr/data/zmod/zmod
#
# Z-Mod moved its tree out of /usr/data/config/mod (its own fix_config.sh
# migrates old installs) to /usr/data/zmod/zmod, the path of Moonraker's
# [update_manager Z-Mod], and links its moonraker.conf into the config dir
# from there. That tree carries .shell/zmod.sh and neither Forge-X descriptor.

zmod_sandbox() {
    mkdir -p "$SANDBOX/usr/data/zmod/zmod/.shell"
    touch "$SANDBOX/usr/data/zmod/zmod/.shell/zmod.sh"
    export HELIX_ZMOD_TREE_CANDIDATES="$SANDBOX/usr/data/zmod/zmod"
    export HELIX_MOD_TREE_CANDIDATES="$SANDBOX/no/forge-x/tree"
    export HELIX_MOD_CHROOT_CANDIDATES="$SANDBOX/no/chroot/here"
}

@test "Z-Mod's tree is found by zmod.sh, is not Forge-X, and is owned through a link" {
    export HELIX_ZMOD_TREE_CANDIDATES="$SANDBOX/usr/data/config/mod"
    export HELIX_MOD_CHROOT_CANDIDATES="$SANDBOX/no/chroot/here"
    host_profile_probe
    [ -z "$HOST_ZMOD_ROOT" ] || fail "a platform.sh tree read as Z-Mod: $HOST_ZMOD_ROOT"

    zmod_sandbox
    host_profile_probe
    [ "$HOST_ZMOD_ROOT" = "$SANDBOX/usr/data/zmod/zmod" ] || fail "HOST_ZMOD_ROOT='$HOST_ZMOD_ROOT'"
    # HOST_MOD_ROOT is the Forge-X tree: the flavor and payload contract key on it.
    [ -z "$HOST_MOD_ROOT" ] || fail "HOST_MOD_ROOT='$HOST_MOD_ROOT' on a Z-Mod tree"
    [ "$HOST_SERVICE_MECHANISM" = "systemd" ]
    [ -z "$HOST_MOONRAKER_USER_CONF" ]
    run detect_mod_flavor
    [ "$output" != "forge_x" ] || fail "a Z-Mod tree read as Forge-X"

    : > "$SANDBOX/usr/data/zmod/zmod/moonraker.conf"
    mkdir -p "$SANDBOX/usr/data/config"
    ln -s "$SANDBOX/usr/data/zmod/zmod/moonraker.conf" "$SANDBOX/usr/data/config/moonraker.conf"
    host_path_is_mod_owned "$SANDBOX/usr/data/zmod/zmod/moonraker.conf" || fail "own conf not owned"
    host_path_is_mod_owned "$SANDBOX/usr/data/config/moonraker.conf" || fail "linked conf not owned"
    ! host_path_is_mod_owned "$SANDBOX/usr/data/config/mod_data/user.moonraker.conf" || fail "user conf owned"
}
