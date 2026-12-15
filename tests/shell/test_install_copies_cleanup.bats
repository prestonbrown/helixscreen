#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# cleanup_install_copies (platform.sh): once an install is verified, the copies
# it took of printer files before editing them are deleted, and only those.
# Nothing reads them back; the copies uninstall restores from have other names.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_MOONRAKER_SOURCED \
        _HELIX_PLATFORM_SOURCED _HELIX_PRINT_CONF_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"
    install_gnu_sed_shim

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export KLIPPER_HOME="$BATS_TEST_TMPDIR/home"
    unset KLIPPER_CONFIG_DIR HOST_MOONRAKER_USER_CONF MOONRAKER_RESTART_RC
    INSTALL_COPIES=""
    CFG="$KLIPPER_HOME/printer_data/config"
    mkdir -p "$INSTALL_DIR/config" "$CFG"
    printf '[server]\nhost: 0.0.0.0\n' > "$CFG/moonraker.conf"
}

@test "cleanup_install_copies: the moonraker.conf copy this run took is deleted once Moonraker restarted on it, the edit stays" {
    add_update_manager_section "$CFG/moonraker.conf"
    [ -f "$CFG/moonraker.conf.bak.helixscreen" ] || fail "no copy taken before the edit"
    MOONRAKER_RESTART_RC=0

    cleanup_install_copies

    [ ! -e "$CFG/moonraker.conf.bak.helixscreen" ] || fail "copy left behind"
    grep -qx '\[update_manager helixscreen\]' "$CFG/moonraker.conf"
}

@test "cleanup_install_copies: a copy of an included conf outside the config dir is deleted too" {
    local inc="$BATS_TEST_TMPDIR/mod/user.moonraker.conf"
    mkdir -p "${inc%/*}"
    printf '[server]\n' > "$inc"
    add_update_manager_section "$inc"
    [ -f "$inc.bak.helixscreen" ] || fail "no copy taken before the edit"
    MOONRAKER_RESTART_RC=0

    cleanup_install_copies

    [ ! -e "$inc.bak.helixscreen" ] || fail "copy left behind"
}

@test "cleanup_install_copies: copies an earlier run left in the config dir are deleted" {
    echo old > "$CFG/moonraker.conf.bak.helixscreen"
    echo old > "$CFG/printer.cfg.pre-helix"
    echo old > "$CFG/printer.base.cfg.pre-helix"
    MOONRAKER_RESTART_RC=0

    cleanup_install_copies

    [ ! -e "$CFG/moonraker.conf.bak.helixscreen" ]
    [ ! -e "$CFG/printer.cfg.pre-helix" ]
    [ ! -e "$CFG/printer.base.cfg.pre-helix" ]
}

@test "cleanup_install_copies: names the installer does not make are left alone" {
    local f
    for f in moonraker.conf.bak printer.cfg.bak printer.cfg.orig helix-screen.release.bak \
        helixscreen.pre-fresh moonraker.conf.bak.helixscreen-uninstall printer.cfg.helix-bak \
        moonraker.conf.bak.helixscreen.1; do
        echo keep > "$CFG/$f"
    done

    cleanup_install_copies

    for f in moonraker.conf.bak printer.cfg.bak printer.cfg.orig helix-screen.release.bak \
        helixscreen.pre-fresh moonraker.conf.bak.helixscreen-uninstall printer.cfg.helix-bak \
        moonraker.conf.bak.helixscreen.1; do
        [ -f "$CFG/$f" ] || fail "deleted $f, which the installer never makes"
    done
    [ -f "$CFG/moonraker.conf" ]
}

@test "cleanup_install_copies: the AD5M screw_thread fix's copy is deleted, the fix stays" {
    printf '[screws_tilt_adjust]\nscrew_thread: CW-M4\n' > "$CFG/printer.base.cfg"
    platform=ad5m AD5M_FIRMWARE=klipper_mod fix_ad5m_klipper_config
    [ -f "$CFG/printer.base.cfg.pre-helix" ] || fail "no copy taken before the fix"
    # Not where the earlier-run sweep looks, so only this run's record finds it.
    KLIPPER_HOME="$BATS_TEST_TMPDIR/elsewhere"

    cleanup_install_copies

    [ ! -e "$CFG/printer.base.cfg.pre-helix" ] || fail "copy left behind"
    grep -qx 'screw_thread: CCW-M4' "$CFG/printer.base.cfg"
}

@test "cleanup_install_copies: with no Klipper config dir known it still succeeds" {
    KLIPPER_HOME=""
    run cleanup_install_copies
    [ "$status" -eq 0 ]
}

@test "cleanup_install_copies: the moonraker.conf copy stays while Moonraker has not restarted on the edit" {
    add_update_manager_section "$CFG/moonraker.conf"
    echo old > "$CFG/printer.cfg.pre-helix"
    MOONRAKER_RESTART_RC=4

    run cleanup_install_copies

    [ "$status" -eq 0 ]
    [ -f "$CFG/moonraker.conf.bak.helixscreen" ] || fail "deleted the copy Moonraker may still need"
    [[ "$output" == *"$CFG/moonraker.conf.bak.helixscreen"* ]] || fail "kept it without saying where: $output"
    [ ! -e "$CFG/printer.cfg.pre-helix" ] || fail "kept a copy Moonraker never reads"
}

@test "cleanup_install_copies: an edit after the run's last restart keeps its copy" {
    MOONRAKER_RESTART_RC=0
    add_update_manager_section "$CFG/moonraker.conf"

    cleanup_install_copies

    [ -f "$CFG/moonraker.conf.bak.helixscreen" ] || fail "deleted the copy of an edit Moonraker never loaded"
}

@test "cleanup_install_copies: an earlier run's moonraker.conf copy stays through a run that never restarted Moonraker" {
    echo old > "$CFG/moonraker.conf.bak.helixscreen"
    echo old > "$CFG/printer.cfg.pre-helix"

    cleanup_install_copies

    [ -f "$CFG/moonraker.conf.bak.helixscreen" ] || fail "deleted a copy no restart has vouched for"
    [ ! -e "$CFG/printer.cfg.pre-helix" ] || fail "kept a copy Moonraker never reads"
}
