#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The STANDALONE uninstaller's --mod-payload arm.

setup() {
    load helpers
    install_gnu_sed_shim

    # Source the bundled uninstaller (its trailing case guard skips main).
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED \
          _HELIX_PLATFORM_SOURCED _HELIX_PERMISSIONS_SOURCED \
          _HELIX_REQUIREMENTS_SOURCED _HELIX_FORGEX_SOURCED \
          _HELIX_SERVICE_SOURCED _HELIX_MOONRAKER_SOURCED \
          _HELIX_CAMERA_SOURCED _HELIX_UNINSTALL_SOURCED
    # shellcheck disable=SC1090
    . "$UNINSTALL_BUNDLE"

    SANDBOX="$BATS_TEST_TMPDIR/root"
    MOD_ROOT="$SANDBOX/usr/data/config/mod"
    MOD_DATA="$SANDBOX/usr/data/config/mod_data"
    PAYLOAD_ROOT="$MOD_DATA/helixscreen"
    USER_CONF="$MOD_DATA/user.moonraker.conf"

    mkdir -p "$MOD_ROOT/.shell" \
             "$MOD_ROOT/.root" \
             "$PAYLOAD_ROOT/bin" \
             "$PAYLOAD_ROOT/config" \
             "$MOD_DATA"
    touch "$MOD_ROOT/.shell/platform.sh"
    printf '#!/bin/sh\n' > "$PAYLOAD_ROOT/bin/helix-screen"
    printf '{}\n' > "$PAYLOAD_ROOT/config/settings.json"

    printf "[Variables]\ndisplay = 'HEADLESS'\n" > "$MOD_DATA/variables.cfg"
    printf 'STOCK\n' > "$MOD_DATA/helixscreen_prev_display"

    cat > "$USER_CONF" <<'EOF'
# Managed by the mod
[include /usr/data/config/mod/moonraker.conf]

# HelixScreen auto-update stanza (written by the installer's --auto-update)
[update_manager helixscreen]
type: web
path: /usr/data/config/mod_data/helixscreen

[server]
host: 0.0.0.0
EOF

    SUDO=""
    export SUDO
    HOST_MOD_ROOT="$MOD_ROOT"
    HOST_MOONRAKER_USER_CONF="$USER_CONF"
    INSTALL_DIR="$PAYLOAD_ROOT"
    HELIX_MOD_PAYLOAD=""
    # The fixture is a forge-x mod host: the takeover ran under that flavor,
    # and the arm's display restore is flavor-gated to match.
    AD5M_FIRMWARE=forge_x
}

@test "armed run restores the display mode, drops the stanza and removes the payload root" {
    HELIX_MOD_PAYLOAD=1
    run uninstall_mod_payload
    [ "$status" -eq 0 ] || fail "armed run failed: $output"
    grep -q "^display = 'STOCK'$" "$MOD_DATA/variables.cfg" || fail "display mode not restored"
    [ ! -e "$MOD_DATA/helixscreen_prev_display" ] || fail "restore record survived"
    [ ! -d "$PAYLOAD_ROOT" ] || fail "payload root still present"
    refute_grep 'update_manager helixscreen' "$USER_CONF"
    grep -q '^\[include /usr/data/config/mod/moonraker.conf\]$' "$USER_CONF" || fail "the mod's include was lost"
    grep -q '^\[server\]$' "$USER_CONF" || fail "an unrelated section was dropped"
}

@test "unarmed run leaves the payload root alone" {
    HELIX_MOD_PAYLOAD=""

    run uninstall_mod_payload
    [ "$status" -eq 0 ] || fail "unarmed run should no-op cleanly, got: $output"

    [ -d "$PAYLOAD_ROOT" ] || fail "payload root removed by an unarmed run"
    grep -q "^display = 'HEADLESS'$" "$MOD_DATA/variables.cfg" \
        || fail "display mode touched by an unarmed run"
    grep -q 'update_manager helixscreen' "$USER_CONF" \
        || fail "user conf touched by an unarmed run"
}

# A $SUDO shim that records its arguments and runs the real command, so a
# test can count how many times a privileged write actually ran.
make_sudo_shim() {
    SUDO="$BATS_TEST_TMPDIR/sudo-shim"
    cat > "$SUDO" <<EOF
#!/bin/sh
echo "\$*" >> "$BATS_TEST_TMPDIR/sudo.log"
exec "\$@"
EOF
    chmod +x "$SUDO"
    export SUDO
}

@test "an armed uninstall restores the recorded display mode exactly once across its callers" {
    local mode
    for mode in HEADLESS STOCK; do
        rm -f "$BATS_TEST_TMPDIR/sudo.log"
        printf "[Variables]\ndisplay = 'HEADLESS'\n" > "$MOD_DATA/variables.cfg"
        printf '%s\n' "$mode" > "$MOD_DATA/helixscreen_prev_display"
        mkdir -p "$PAYLOAD_ROOT/bin"
        (
            HELIX_MOD_PAYLOAD=1 AD5M_FIRMWARE=forge_x PREVIOUS_UI_SCRIPT="" PREVIOUS_UIS="" platform=ad5x
            INSTALL_DIR="$PAYLOAD_ROOT"
            make_sudo_shim
            uninstall_mod_payload
            reenable_previous_ui
            case "${restored_ui:-}" in *GuppyScreen*) exit 1 ;; esac
        ) || { echo "row: $mode: failed or reported GuppyScreen"; return 1; }
        grep -q "^display = '$mode'$" "$MOD_DATA/variables.cfg" || { echo "row: $mode: $(cat "$MOD_DATA/variables.cfg")"; return 1; }
        [ "$(grep -c "sed -i .*variables.cfg" "$BATS_TEST_TMPDIR/sudo.log")" -eq 1 ] || { echo "row: $mode: not once"; return 1; }
    done
}

@test "the arm restores the display only for the flavor the takeover targeted" {
    printf 'STOCK\n' > "$MOD_DATA/helixscreen_prev_display"
    HELIX_MOD_PAYLOAD=1
    AD5M_FIRMWARE=zmod

    run uninstall_mod_payload
    [ "$status" -eq 0 ] || fail "arm failed: $output"

    grep -q "^display = 'HEADLESS'$" "$MOD_DATA/variables.cfg" \
        || fail "display mode touched on a non-forge_x flavor"
    [ -e "$MOD_DATA/helixscreen_prev_display" ] \
        || fail "restore record consumed on a non-forge_x flavor"
    [ ! -d "$PAYLOAD_ROOT" ] || fail "payload root not removed"
}

make_custom_root() {
    CUSTOM_ROOT="$SANDBOX/usr/data/helixscreen"
    mkdir -p "$CUSTOM_ROOT/bin" "$CUSTOM_ROOT-repo"
    printf '#!/bin/sh\n' > "$CUSTOM_ROOT/bin/helix-screen"
    printf 'clone\n' > "$CUSTOM_ROOT-repo/HEAD"
}

@test "an armed uninstall removes one root: the flag's, else the recorded one, else the default" {
    local name flag record gone kept
    make_custom_root
    local custom="$CUSTOM_ROOT" default="$PAYLOAD_ROOT"
    while IFS='|' read -r name flag record gone kept; do
        mkdir -p "$default/bin" "$default/config"
        make_custom_root
        rm -f "$MOD_DATA/helixscreen_payload_root"
        [ -z "$record" ] || printf '%s\n' "$custom" > "$MOD_DATA/helixscreen_payload_root"
        HELIX_MOD_PAYLOAD=1 AD5M_FIRMWARE=forge_x INSTALL_DIR="$default" MOD_PAYLOAD_ROOT="${flag:+$custom}"
        uninstall_mod_payload >/dev/null || { echo "row: $name: failed"; return 1; }
        [ ! -d "${!gone}" ] || { echo "row: $name: $gone root survived"; return 1; }
        [ -d "${!kept}" ] || { echo "row: $name: $kept root was removed"; return 1; }
        # The generic sweeps that follow agree with the arm, and the record goes with its root.
        [ "$INSTALL_DIR" = "${!gone}" ] || { echo "row: $name: INSTALL_DIR=$INSTALL_DIR"; return 1; }
        [ "$gone" != custom ] || { [ ! -d "$custom-repo" ] && [ ! -e "$MOD_DATA/helixscreen_payload_root" ]; } ||
            { echo "row: $name: the repo clone or the record is left"; return 1; }
    done <<'ROWS'
flag|yes||custom|default
record||yes|custom|default
neither|||default|custom
ROWS
}

@test "the shipped uninstaller's main() runs the payload arm only under --mod-payload" {
    make_custom_root
    run main --help
    contains "--mod-payload" "$output"
    detect_platform() { echo ad5x; }
    detect_mod_flavor() { echo forge_x; }
    local f
    for f in host_profile_probe ad5x_check_chroot_context set_install_paths guard_self_delete check_permissions \
        detect_init_system stop_helixscreen remove_service remove_moonraker_plugin remove_installation \
        reenable_previous_ui resolve_x86_flavour; do
        eval "$f() { :; }"
    done
    AD5M_FIRMWARE=""
    ( main --force --payload-root "$CUSTOM_ROOT" ) >/dev/null 2>&1
    [ -d "$CUSTOM_ROOT" ] || fail "an unarmed run removed the payload root"
    grep -q "^display = 'HEADLESS'$" "$MOD_DATA/variables.cfg" || fail "an unarmed run touched the display"
    ( main --force --mod-payload --payload-root "$CUSTOM_ROOT" ) >/dev/null 2>&1
    [ ! -d "$CUSTOM_ROOT" ] || fail "the armed run left the named root"
    grep -q "^display = 'STOCK'$" "$MOD_DATA/variables.cfg" || fail "the armed run did not restore the display"
}

@test "a --payload-root or record naming a directory that is not ours refuses, touching nothing" {
    mkdir -p "$SANDBOX/usr/data"
    local source flag
    for source in payload-root helixscreen_payload_root; do
        echo "row: $source"
        flag="$SANDBOX/usr/data"
        rm -f "$MOD_DATA/helixscreen_payload_root"
        [ "$source" = payload-root ] || { flag=""; printf '%s\n' "$SANDBOX/usr/data" > "$MOD_DATA/helixscreen_payload_root"; }
        HELIX_MOD_PAYLOAD=1 MOD_PAYLOAD_ROOT="$flag" run uninstall_mod_payload
        [ "$status" -ne 0 ] || { echo "row: $source: acted"; return 1; }
        contains "$source" "$output"
        [ -d "$SANDBOX/usr/data" ] && [ -d "$PAYLOAD_ROOT" ] || { echo "row: $source: removed something"; return 1; }
        grep -q "^display = 'HEADLESS'$" "$MOD_DATA/variables.cfg" || { echo "row: $source: display touched"; return 1; }
    done
}
