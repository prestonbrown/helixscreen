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

@test "cleanup_install_copies: every copy from this and earlier runs goes once Moonraker restarted, the edits stay" {
    # This run's: the moonraker.conf edit, an included conf outside the config
    # dir, and the AD5M screw_thread fix.
    local inc="$BATS_TEST_TMPDIR/mod/user.moonraker.conf" f copies
    mkdir -p "${inc%/*}"
    printf '[server]\n' > "$inc"
    add_update_manager_section "$CFG/moonraker.conf"
    add_update_manager_section "$inc"
    printf '[screws_tilt_adjust]\nscrew_thread: CW-M4\n' > "$CFG/printer.base.cfg"
    platform=ad5m AD5M_FIRMWARE=klipper_mod fix_ad5m_klipper_config
    copies="$CFG/moonraker.conf.bak.helixscreen $inc.bak.helixscreen $CFG/printer.base.cfg.pre-helix"
    for f in $copies; do [ -f "$f" ] || fail "no copy taken: $f"; done
    # An earlier run's, which only the config-dir sweep finds.
    echo old > "$CFG/printer.cfg.pre-helix"
    MOONRAKER_RESTART_RC=0

    cleanup_install_copies

    for f in $copies "$CFG/printer.cfg.pre-helix"; do [ ! -e "$f" ] || fail "copy left behind: $f"; done
    grep -qx '\[update_manager helixscreen\]' "$CFG/moonraker.conf"
    grep -qx 'screw_thread: CCW-M4' "$CFG/printer.base.cfg"
}

# A sweep with no record of this run finds the copies earlier runs left.
@test "cleanup_install_copies: with nothing from this run, earlier runs' copies are deleted" {
    local f
    for f in moonraker.conf.bak.helixscreen printer.cfg.pre-helix printer.base.cfg.pre-helix; do
        echo old > "$CFG/$f"
    done
    MOONRAKER_RESTART_RC=0

    cleanup_install_copies

    for f in moonraker.conf.bak.helixscreen printer.cfg.pre-helix printer.base.cfg.pre-helix; do
        [ ! -e "$CFG/$f" ] || fail "left $f"
    done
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

# edit: Moonraker did not restart on this run's edit. late: the edit came after
# the restart. earlier: an earlier run's copy, and no restart this run.
@test "cleanup_install_copies: the moonraker.conf copy stays until Moonraker restarted on the edit" {
    local from
    for from in edit late earlier; do
        rm -f "$CFG"/*.bak.helixscreen
        printf '[server]\nhost: 0.0.0.0\n' > "$CFG/moonraker.conf"
        unset MOONRAKER_RESTART_RC
        INSTALL_COPIES=""
        case "$from" in
            edit) add_update_manager_section "$CFG/moonraker.conf"; MOONRAKER_RESTART_RC=4 ;;
            late) MOONRAKER_RESTART_RC=0; add_update_manager_section "$CFG/moonraker.conf" ;;
            earlier) echo old > "$CFG/moonraker.conf.bak.helixscreen" ;;
        esac
        echo old > "$CFG/printer.cfg.pre-helix"

        run cleanup_install_copies

        [ "$status" -eq 0 ] && [ -f "$CFG/moonraker.conf.bak.helixscreen" ] || fail "$from: copy deleted"
        [ ! -e "$CFG/printer.cfg.pre-helix" ] || fail "$from: kept a copy Moonraker never reads"
        [ "$from" != edit ] || contains "$CFG/moonraker.conf.bak.helixscreen" "$output" || fail "kept it without saying where"
    done
}
