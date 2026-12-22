#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_wifi_pii_logging.py — the network-PII log gate.
#
# The gate flags SSIDs, BSSIDs and MACs logged at debug level or above, because
# the log ring is captured at debug regardless of the user's verbosity and is
# uploaded by the debug bundle, the crash reporter, and the `ctl log` RPC.

GATE="scripts/check_wifi_pii_logging.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

# One bad call per line (the last wraps onto a second line). The gate must
# report every one, by its line number.
@test "every network identifier logged above trace is reported" {
    local -a rows=(
        'spdlog::debug("[X] ssid=@@", status.ssid);'
        'spdlog::info("[X] Connecting to @@", ssid);'
        'spdlog::warn("[X] @@ timed out", network.ssid);'
        'spdlog::error("[X] no such network: @@", net->ssid);'
        'spdlog::debug("[X] AP @@", entry.bssid);'
        'spdlog::debug("[X] MAC for @@: @@", iface, mac_address);'
        'spdlog::info("[X] WiFi (@@)", wifi_manager_->get_connected_ssid());'
        'spdlog::debug("[X] MAC @@", backend_->get_mac_address());'
        'LOG_ERROR_INTERNAL("Failed to create item for SSID: @@", network.ssid);'
        'NOTIFY_ERROR("Failed to connect to @@", ssid);'
        'NOTIFY_WARNING("title", "Failed: @@", ssid);'
        'NOTIFY_INFO("title", "Failed: @@", ssid);'
        'NOTIFY_SUCCESS("title", "Failed: @@", ssid);'
        'NOTIFY_ERROR_T("title", "Failed: @@", ssid);'
        'NOTIFY_WARNING_T("title", "Failed: @@", ssid);'
        'NOTIFY_INFO_T("title", "Failed: @@", ssid);'
        'NOTIFY_SUCCESS_T("title", "Failed: @@", ssid);'
        'NOTIFY_ERROR_MODAL("title", "Failed: @@", ssid);'
        # names_in_text scrubs only shapes, so an SSID through it is still raw.
        'spdlog::error("[X] @@", helix::redact::names_in_text(ssid));'
        'spdlog::error("[X] @@", helix::redact::names_in_text(target_ssid, other));'
        # '_' is a word character, so these have no word boundary around ssid/mac.
        'spdlog::error("[X] @@", connecting_ssid_);'
        'spdlog::info("[X] @@", clean_ssid);'
        'spdlog::info("[X] @@", wifi_ssid);'
        'spdlog::info("[X] @@", current_ssid_);'
        'spdlog::info("[X] @@", ssid_to_join);'
        'spdlog::info("[X] @@", ssid_from_config);'
        'spdlog::debug("[X] @@", bt_mac);'
        'spdlog::debug("[X] @@", real_mac_);'
        'spdlog::debug("[X] @@", device_mac);'
        'spdlog::debug("[X] @@", mac_addr);'
        # The raw value beside a length check.
        'spdlog::debug("[X] @@ (len=@@)", mac, mac.size());'
        $'spdlog::debug("[X] connected=@@ ssid=@@",\n              status.connected, status.ssid);'
    )
    local src="$BATS_TEST_TMPDIR/case.cpp" i
    printf '%s\n' "${rows[@]}" > "$src"
    run python3 "$GATE" "$src"
    [ "$status" -eq 1 ]
    for i in "${!rows[@]}"; do
        [[ "$output" == *"case.cpp:$((i + 1)): "* ]] || { echo "row not reported: ${rows[i]}"; return 1; }
    done
}
