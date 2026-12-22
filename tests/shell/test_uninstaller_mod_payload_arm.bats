#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The STANDALONE uninstaller's --mod-payload arm.
#
# bundle-uninstaller.sh's main() must be able to undo a payload-contract
# install: its sweeps refuse mod-owned paths by design, so an operator who
# installed with the (auto-detected) payload contract could not uninstall --
# the shipped uninstaller exited at the mod-owned refusal and left the payload
# subtree, the display takeover and the optional user.moonraker.conf stanza all
# in place. The arm makes that removal an explicit opt-in:
#   sh uninstall.sh --mod-payload
# arms the same mod-owned exemption install.sh uses and runs the payload-root
# uninstall: display-mode restore FIRST (while the payload is still in place),
# then the stanza, then the payload subtree.
#
# The tests drive the GENERATED uninstall.sh, because the arm's value
# is reachability: a lib function nothing calls is the exact dead-code shape
# test_uninstall_platform_restore_wiring.bats was written to catch.
#
# No `set +e` here, deliberately: bats detects a failing assertion through its
# ERR discipline, and disarming it makes every test in the file vacuously
# green (a mutation that restored the display mode under an unarmed run once
# sailed through exactly that way). The bundle ships `set -e`, which is safe
# because every call below is run-wrapped or || fail-guarded.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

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

    # An AD5X-shaped mod host, post payload install:
    #   - payload root at the mod_data sibling of the mod tree (the probed
    #     default), recorded by the install
    #   - display mode taken over (HEADLESS) with the arrival recorded (STOCK)
    #   - an --auto-update stanza in the mod's user.moonraker.conf
    #
    # HOST_* are set AFTER sourcing: host_profile.sh declares them blank at
    # source time, so a pre-source assignment is silently wiped.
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
    # Without the arm nothing the arm does may happen as a side effect of a
    # plain uninstall run: the removal is gated on HELIX_MOD_PAYLOAD itself,
    # which stands guard wherever the root sits - inside the mod's namespaces
    # or, like the default, beside them.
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

# --- F1: the display restore runs exactly once across the stacked callers ---
#
# The armed uninstall stacks THREE uninstall_forgex callers on a forge_x host:
# the payload arm, restore_previous_ui_platform, and reenable_previous_ui's
# own forge_x branch. A second call finds the restore record already consumed
# and must not fall back to GUPPY, which would rewrite a still-HEADLESS rig.

# A second restore of a HEADLESS arrival would read it as GuppyScreen's and
# rewrite it, so the stacked callers restore once, to the recorded mode.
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
    # Gating coherence: the takeover (configure_platform) runs the forgex
    # display takeover only for forge_x, so the arm's restore must key on the
    # same flavor -- not on the module merely being present. A Z-Mod payload
    # install never took the display over.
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

# --- F2: the payload root is where the operator put it ---
#
# --payload-root lets an install land outside the probed default (the
# OTA-durable seam), so an armed uninstall must remove THAT root: the flag on
# this run, else the root the install recorded in mod_data, else the probed
# default.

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

# --- bundle main() wiring: the arm must be reachable from the shipped CLI ---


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

# --- R2b: a root that is not recognisably ours is refused, never removed ---
#
# The arm's resolved root gets install's name gating; without it
# --payload-root /usr/data (or a corrupted record — the tee write is
# non-atomic) could rm -rf an arbitrary existing directory. Every tier of the
# resolution now passes the same last-component-helixscreen gate install
# roots pass; a refusal names the offending source and touches nothing.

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
