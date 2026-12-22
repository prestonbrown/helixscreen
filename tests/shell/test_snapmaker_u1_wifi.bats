#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for the Snapmaker U1 WiFi-decouple logic in hooks-snapmaker-u1.sh.
#
# The stock Snapmaker UI (which HelixScreen replaces) is what loads the user's
# saved WiFi credentials into wpa_supplicant at runtime. With the stock UI
# disabled, nothing restores WiFi unless HelixScreen does. The old hook tried
# once, synchronously, in platform_pre_start — racing wpa_supplicant/wlan0 at
# early boot and silently failing, AND coupling network recovery to helix's
# lifetime so a momentary helix death stranded the device off-network.
#
# The fix: a synchronous, idempotent apply (_helix_wifi_apply_saved) wrapped in
# a DETACHED, retrying worker (ensure_wifi_associated) that outlives helix.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOK="$WORKTREE_ROOT/assets/config/platform/hooks-snapmaker-u1.sh"

setup() {
    load helpers

    export SAVED_CONF="$BATS_TEST_TMPDIR/wpa_supplicant.conf"
    export WPA_LOG="$BATS_TEST_TMPDIR/wpa_cli_calls.log"

    # Point the hook at our temp paths instead of the device locations.
    export HELIX_SAVED_WPA="$SAVED_CONF"
    export HELIX_WIFI_FLAG="$BATS_TEST_TMPDIR/wifi-restore.active"
    export HELIX_WIFI_IFACE="wlan0"

    cat > "$SAVED_CONF" <<'EOF'
ctrl_interface=/var/run/wpa_supplicant
network={
    ssid="MyNet"
    psk="secretpass"
}
EOF
}

# Mock wpa_cli. STATUS_STATE controls what `status` reports; every call is
# appended to WPA_LOG so tests can assert what the hook drove.
mock_wpa_cli() {
    local status_state="$1"  # e.g. SCANNING or COMPLETED
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/wpa_cli" <<EOF
#!/bin/sh
echo "wpa_cli \$*" >> "$WPA_LOG"
# args: -i <iface> <cmd> ...
cmd="\$3"
case "\$cmd" in
    status)      echo "wpa_state=$status_state" ;;
    add_network) echo "0" ;;
    *)           echo "OK" ;;
esac
exit 0
EOF
    chmod +x "$BATS_TEST_TMPDIR/bin/wpa_cli"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
}

@test "u1 hook: ensure_wifi_associated returns at once and the detached restore pushes the saved network" {
    mock_wpa_cli SCANNING
    mock_command_script "sleep" 'exit 0'
    run sh -c ". \"$HOOK\"; ensure_wifi_associated"
    [ "$status" -eq 0 ]
    /bin/sleep 1
    local want
    for want in add_network 'set_network 0 ssid "MyNet"' 'set_network 0 psk "secretpass"' 'select_network 0'; do
        grep -qF "$want" "$WPA_LOG" || { echo "row: $want: $(cat "$WPA_LOG")"; return 1; }
    done
}

@test "u1 hook: an associated interface, or no saved network, changes nothing" {
    local name state call
    for name in "associated apply" "no saved config" "associated ensure"; do
        rm -f "$WPA_LOG"
        state=COMPLETED call=_helix_wifi_apply_saved
        [ "$name" != "no saved config" ] || { state=SCANNING; mv "$SAVED_CONF" "$SAVED_CONF.aside"; }
        [ "$name" != "associated ensure" ] || call=ensure_wifi_associated
        mock_wpa_cli "$state"
        run sh -c '. "$1"; "$2"' sh "$HOOK" "$call"
        [ "$name" != "associated ensure" ] || sleep 1
        refute_grep 'add_network\|select_network' "$WPA_LOG" 2>/dev/null || { echo "row: $name"; return 1; }
        if [ "$name" = "no saved config" ]; then
            [ "$status" -ne 0 ] && [ ! -f "$WPA_LOG" ] || { echo "row: $name: wpa_cli ran"; return 1; }
            mv "$SAVED_CONF.aside" "$SAVED_CONF"
        fi
    done
}
