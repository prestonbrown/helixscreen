#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The platform restores must be reachable from the shipped uninstall.sh, which
# has its own main() and never calls the uninstall() that install.sh uses.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    install_gnu_sed_shim

    export MOCK_ROOT="$BATS_TEST_TMPDIR/u1"
    mkdir -p "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/usr/bin" "$MOCK_ROOT/oem"

    # Post-install U1 state, as snapmaker-u1-setup-autostart.sh leaves it:
    # debug flag set (by the installer, which marks it), stock UI binary
    # neutralized, launchers taken over with the originals parked alongside as
    # .stock.
    touch "$MOCK_ROOT/oem/.debug" "$MOCK_ROOT/oem/.debug.helixscreen"
    printf '#!/bin/sh\necho stock gui\n' > "$MOCK_ROOT/usr/bin/gui"
    chmod a-x "$MOCK_ROOT/usr/bin/gui"
    printf '#!/bin/sh\n# HelixScreen delegate\n' > "$MOCK_ROOT/etc/init.d/S99fb-http"
    chmod +x "$MOCK_ROOT/etc/init.d/S99fb-http"
    printf '#!/bin/sh\n# STOCK fb-http\n' > "$MOCK_ROOT/etc/init.d/S99fb-http.stock"
    printf '#!/bin/sh\n# STOCK input-event-daemon\n' > "$MOCK_ROOT/etc/init.d/S99input-event-daemon.stock"

    # Redirect the bundle's absolute host paths into MOCK_ROOT, and drop the
    # trailing `case "${0##*/}" in uninstall.sh) main "$@" ;;` dispatch so sourcing
    # only defines functions.
    BUNDLE="$BATS_TEST_TMPDIR/bundle_under_test.sh"
    sed -e "s|/etc/init\.d|$MOCK_ROOT/etc/init.d|g" \
        -e "s|/usr/bin/gui|$MOCK_ROOT/usr/bin/gui|g" \
        -e "s|/oem/\.debug|$MOCK_ROOT/oem/.debug|g" \
        "$UNINSTALL_BUNDLE" \
        | sed '/^case "\${0##\*\/}" in$/,+2d' > "$BUNDLE"
    export BUNDLE

    # Safety net: nothing under test may touch the real host paths.
    ! grep -qE '(^|[^A-Za-z0-9_.-])/oem/\.debug' "$BUNDLE"
    ! grep -qE '(^|[^A-Za-z0-9_.-])/usr/bin/gui' "$BUNDLE"
}

# main() itself, with every step that would act on this host stubbed out.
_run_uninstaller() {
    bash -c '
        . "$BUNDLE" 2>/dev/null
        log_info(){ echo "INFO: $*"; }
        log_warn(){ echo "WARN: $*"; }
        log_success(){ echo "OK: $*"; }
        detect_platform() { echo snapmaker-u1; }
        for f in host_profile_probe ad5x_check_chroot_context set_install_paths guard_self_delete \
            check_permissions detect_init_system stop_helixscreen remove_service remove_moonraker_plugin \
            remove_update_manager_section remove_installation resolve_x86_flavour clean_helix_state_dirs \
            _drop_uninstalling_sentinel; do
            eval "$f() { :; }"
        done
        SUDO=""; AD5M_FIRMWARE=""; PREVIOUS_UI_SCRIPT=""; PREVIOUS_UIS=""
        export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var" HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root"
        main --force
    '
}

@test "the shipped uninstaller on a U1 gives the screen back to the stock UI and says so" {
    run _run_uninstaller
    [ "$status" -eq 0 ] || fail "$output"
    [ -x "$MOCK_ROOT/usr/bin/gui" ]
    [ ! -f "$MOCK_ROOT/oem/.debug" ]
    local l
    for l in S99fb-http S99input-event-daemon; do
        [ ! -f "$MOCK_ROOT/etc/init.d/$l.stock" ] && grep -q "STOCK" "$MOCK_ROOT/etc/init.d/$l" ||
            { echo "row: $l: not restored"; return 1; }
    done
    refute_grep "HelixScreen delegate" "$MOCK_ROOT/etc/init.d/S99fb-http"
    contains "Snapmaker stock UI" "$output"
    lacks "No previous screen UI found" "$output"
}
