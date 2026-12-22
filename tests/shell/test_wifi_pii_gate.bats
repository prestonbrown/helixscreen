#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_wifi_pii_logging.py — the network-PII log gate.
#
# The gate flags SSIDs, BSSIDs and MACs logged at debug level or above, because
# the log ring is captured at debug regardless of the user's verbosity and is
# uploaded by the debug bundle, the crash reporter, and the `ctl log` RPC.
#
# What these pin, beyond the obvious shapes, is that it reads CODE, not prose.
# The L081 gate shipped matching inside comments and string literals, which
# made the accurate comment the thing you had to delete — so the next person
# wrote a vaguer one. This gate has a worse version of that trap: every one of
# these log calls has the word "ssid" sitting in its format string, so a naive
# line-grep flags a correctly-redacted call. See tests/shell/test_l081_gate.bats.

GATE="scripts/check_wifi_pii_logging.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/wifi_pii_gate"
    mkdir -p "$FIXTURE_DIR"
}

run_gate() {
    printf '%s\n' "$1" > "$FIXTURE_DIR/case.cpp"
    run python3 "$GATE" "$FIXTURE_DIR/case.cpp"
}

# shapes that must fire

@test "flags a raw SSID at debug" {
    run_gate 'void f() {
    spdlog::debug("[WifiBackend] Status: ssid=@@", status.ssid);
}'
    [ "$status" -eq 1 ]
    [[ "$output" == *"SSID"* ]]
}

@test "flags a raw SSID at info" {
    run_gate 'void f() {
    spdlog::info("[WiFiManager] Connecting to @@", ssid);
}'
    [ "$status" -eq 1 ]
}

@test "flags a raw SSID at warn and error" {
    run_gate 'void f() {
    spdlog::warn("[NM] Connection to @@ timed out", network.ssid);
}'
    [ "$status" -eq 1 ]

    run_gate 'void f() {
    spdlog::error("[NM] no such network: @@", net->ssid);
}'
    [ "$status" -eq 1 ]
}

@test "flags a BSSID" {
    run_gate 'void f() {
    spdlog::debug("[WifiBackend] AP @@", entry.bssid);
}'
    [ "$status" -eq 1 ]
    [[ "$output" == *"SSID"* ]]
}

@test "flags a MAC address" {
    run_gate 'void f() {
    spdlog::debug("[wifi_ui] MAC for @@: @@", iface, mac_address);
}'
    [ "$status" -eq 1 ]
    [[ "$output" == *"MAC"* ]]
}

@test "flags get_connected_ssid() and get_mac_address() accessor calls" {
    run_gate 'void f() {
    spdlog::info("[NetworkWidget] Detected WiFi (@@)", wifi_manager_->get_connected_ssid());
}'
    [ "$status" -eq 1 ]

    run_gate 'void f() {
    spdlog::debug("[Wizard] MAC @@", backend_->get_mac_address());
}'
    [ "$status" -eq 1 ]
}

@test "flags the LOG_ERROR_INTERNAL wrapper" {
    run_gate 'void f() {
    LOG_ERROR_INTERNAL("Failed to create item for SSID: @@", network.ssid);
}'
    [ "$status" -eq 1 ]
}

@test "flags a raw SSID in a NOTIFY_ERROR toast (also reaches spdlog::error)" {
    # NOTIFY_ERROR/_T/_MODAL and NOTIFY_WARNING/INFO/SUCCESS all expand to a
    # spdlog call under the hood (see core/error_reporting.h), so an unredacted
    # SSID passed to any of them leaks the same way a bare spdlog::error()
    # call would.
    run_gate 'void f() {
    spdlog::trace("init");
    NOTIFY_ERROR("Failed to connect to @@", ssid);
}'
    [ "$status" -eq 1 ]
    [[ "$output" == *"SSID"* ]]
}

@test "flags every NOTIFY_* variant that carries a raw SSID" {
    for macro in NOTIFY_ERROR NOTIFY_WARNING NOTIFY_INFO NOTIFY_SUCCESS NOTIFY_ERROR_T \
                 NOTIFY_WARNING_T NOTIFY_INFO_T NOTIFY_SUCCESS_T NOTIFY_ERROR_MODAL; do
        run_gate "void f() {
    spdlog::trace(\"init\");
    ${macro}(\"title\", \"Failed: @@\", ssid);
}"
        [ "$status" -eq 1 ]
    done
}

@test "flags a call whose arguments wrap onto later lines" {
    # wifi_backend_wpa_supplicant.cpp:1304 is a two-line call; a per-line
    # scanner misses the argument entirely.
    run_gate 'void f() {
    spdlog::debug("[WifiBackend] Status: connected=@@ ssid=@@ ip=@@ signal=@@",
                  status.connected, status.ssid, status.ip_address, status.signal);
}'
    [ "$status" -eq 1 ]
}

# shapes that must NOT fire

@test "flags an SSID passed to one-argument names_in_text, which scrubs only shapes" {
    run_gate 'void f() {
    spdlog::error("[WifiBackend] Joining failed: @@", helix::redact::names_in_text(ssid));
}'
    [ "$status" -ne 0 ]
}

@test "flags an SSID in the text argument of two-argument names_in_text" {
    run_gate 'void f() {
    spdlog::error("[WifiBackend] Joining failed: @@", helix::redact::names_in_text(target_ssid, other));
}'
    [ "$status" -ne 0 ]
}

# plumbing

# identifier-shape blind spots (regression: the gate shipped missing these) --

@test "flags an SSID buried in a member variable name" {
    # `\bssid\b` does not match here: '_' is a word character, so there is no
    # word boundary. Two live sites in wifi_backend_macos.mm passed the gate
    # this way.
    run_gate 'void f() {
    spdlog::error("[WiFiMacOS] Network not found: @@", connecting_ssid_);
}'
    [ "$status" -eq 1 ]
    [[ "$output" == *"SSID"* ]]
}

@test "flags SSID-bearing locals and parameters of every shape" {
    for ident in clean_ssid wifi_ssid current_ssid_ target_ssid ssid_to_join; do
        run_gate "void f() {
    spdlog::info(\"[X] connecting @@\", $ident);
}"
        [ "$status" -eq 1 ] || {
            echo "missed identifier: $ident"
            return 1
        }
    done
}

@test "flags a MAC buried in a member or prefixed name" {
    for ident in bt_mac real_mac_ device_mac mac_addr; do
        run_gate "void f() {
    spdlog::debug(\"[X] addr @@\", $ident);
}"
        [ "$status" -eq 1 ] || {
            echo "missed identifier: $ident"
            return 1
        }
    done
}

# false-positive shapes found by the first real sweep

@test "still fires on ssid-prefixed identifiers that DO carry a value" {
    # The carve-out above is a suffix denylist, not a blanket 'ssid_*' pass.
    for ident in ssid_to_join ssid_from_config; do
        run_gate "void f() {
    spdlog::info(\"[X] joining @@\", $ident);
}"
        [ "$status" -eq 1 ] || {
            echo "missed identifier: $ident"
            return 1
        }
    done
}

@test "still fires when the raw value is logged beside a length check" {
    # Guards the carve-out above: stripping `.size()` must not blind the gate to
    # the raw value sitting next to it.
    run_gate 'void f() {
    spdlog::debug("[Wizard] WiFi MAC: @@ (len=@@)", mac, mac.size());
}'
    [ "$status" -eq 1 ]
}

# --staged-only content
#
# --staged-only picks its file SET from `git diff --cached`, but must read
# each file's STAGED content (the index blob), not the working tree. Stage a
# violation and then revert the working file to something clean, and a gate
# that reads the working tree reports nothing while the bad blob commits.

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_wifi_pii_logging.py"

setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/wifi-pii-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p src/network
    printf 'void f() { spdlog::info("status: {}", 1); }\n' > src/network/foo.cpp
    git add -A && git commit -qm base
}

