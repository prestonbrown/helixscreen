// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_backend.h"

#include "core/text_io.h"
#include "exception_policy.h"
#include "runtime_config.h"
#include "spdlog/spdlog.h"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#ifdef HELIX_ENABLE_MOCKS
#include "wifi_backend_mock.h"
#endif

#include "platform_build.h"

#ifdef HELIX_MACOS_BUILD
#include "wifi_backend_macos.h"
#elif defined(ESP_PLATFORM)
// esp_wifi backend lives in the firmware tree; only the declaration in
// wifi_backend.h is needed here.
#elif !defined(HELIX_SANDBOXED_APP_BUILD)
#include "netd_protocol.h"
#include "wifi_backend_netd.h"
#include "wifi_backend_networkmanager.h"
#include "wifi_backend_wpa_supplicant.h"
#endif

uint8_t wifi_band_flag_from_frequency(int frequency_mhz) {
    // Channel 1 (2412) through channel 14 (2484), with slack for the channel width.
    if (frequency_mhz >= 2400 && frequency_mhz <= 2500) {
        return WIFI_BAND_2_4GHZ;
    }
    // 4900-5000 is the Japanese/public-safety 4.9GHz allocation, reported by
    // wpa_supplicant as part of the 5GHz band; 5150-5895 covers UNII-1..UNII-4.
    if (frequency_mhz >= 4900 && frequency_mhz <= 5895) {
        return WIFI_BAND_5GHZ;
    }
    // Wi-Fi 6E: 5925-7125 MHz.
    if (frequency_mhz >= 5925 && frequency_mhz <= 7125) {
        return WIFI_BAND_6GHZ;
    }
    return WIFI_BAND_NONE;
}

int wifi_signal_percent_from_dbm(int dbm) {
    // -30 dBm = 100% (excellent), -90 dBm = 0% (unusable)
    return std::max(0, std::min(100, (dbm + 90) * 100 / 60));
}

namespace helix::wifi {

NmDeviceState wifi_parse_nm_device_state(const std::string& value) {
    // NM_DEVICE_STATE_IP_CONFIG (joined, waiting on DHCP) through
    // NM_DEVICE_STATE_ACTIVATED; IP_CHECK and SECONDARIES lie between.
    constexpr int kNmStateIpConfig = 70;
    constexpr int kNmStateActivated = 100;
    NmDeviceState state;
    const std::optional<int> code = helix::text_io::parse_leading<int>(value);
    if (code) {
        state.connected = *code >= kNmStateIpConfig && *code <= kNmStateActivated;
        state.getting_ipv4 = *code == kNmStateIpConfig;
        return state;
    }
    state.connected = value.find("connected") != std::string::npos &&
                      value.find("disconnected") == std::string::npos;
    return state;
}

} // namespace helix::wifi

std::optional<bool> wifi_parse_nm_radio_state(const std::string& output) {
    // Trim whitespace and lowercase — nmcli pads non-terse output and always
    // appends a newline.
    const std::string ws = " \t\r\n";
    const size_t first = output.find_first_not_of(ws);
    if (first == std::string::npos) {
        return std::nullopt;
    }
    const size_t last = output.find_last_not_of(ws);
    std::string word = output.substr(first, last - first + 1);
    for (char& c : word) {
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    }

    if (word == "enabled") {
        return true;
    }
    if (word == "disabled") {
        return false;
    }
    // "missing", "unavailable", an error string, or empty: inconclusive.
    return std::nullopt;
}

std::vector<WiFiNetwork> wifi_merge_networks_by_ssid(const std::vector<WiFiNetwork>& networks) {
    // First-seen order keeps the output deterministic; ssid -> index into `kept`.
    std::unordered_map<std::string, size_t> slot_by_ssid;
    std::vector<WiFiNetwork> kept;
    kept.reserve(networks.size());

    for (const auto& net : networks) {
        auto [it, inserted] = slot_by_ssid.try_emplace(net.ssid, kept.size());
        if (inserted) {
            kept.push_back(net);
            continue;
        }

        WiFiNetwork& existing = kept[it->second];
        // The losing BSS still contributes its band: this is the whole point of
        // the merge. Without it a 5GHz twin simply disappears (helixscreen#1189).
        uint8_t merged_bands = static_cast<uint8_t>(existing.band_mask | net.band_mask);
        const bool merged_saved = existing.saved || net.saved;
        // One BSS that takes WPA2 makes the SSID joinable without WPA3.
        const bool merged_wpa3_only = existing.wpa3_only && net.wpa3_only;
        if (net.signal_strength > existing.signal_strength) {
            existing = net;
        }
        existing.band_mask = merged_bands;
        existing.saved = merged_saved;
        existing.wpa3_only = merged_wpa3_only;
    }

    return kept;
}

namespace helix::wifi {

namespace {
constexpr std::string_view kConnectedSsidKey = "ssid=";
} // namespace

std::string wifi_connected_event_data(const std::string& ssid) {
    return std::string(kConnectedSsidKey) + ssid;
}

std::optional<std::string> wifi_connected_event_ssid(const std::string& data) {
    if (data.compare(0, kConnectedSsidKey.size(), kConnectedSsidKey) != 0)
        return std::nullopt;
    return data.substr(kConnectedSsidKey.size());
}

std::string wifi_connect_failed_event_data(WiFiResult result, const std::string& message) {
    return std::to_string(static_cast<int>(result)) + ":" + message;
}

std::pair<WiFiResult, std::string> wifi_connect_failed_event_parse(const std::string& data) {
    const size_t colon = data.find(':');
    const auto code =
        colon == std::string::npos
            ? std::nullopt
            : helix::text_io::parse_leading<int>(std::string_view(data).substr(0, colon));
    if (!code)
        return {WiFiResult::CONNECTION_FAILED, data};
    return {static_cast<WiFiResult>(*code), data.substr(colon + 1)};
}

} // namespace helix::wifi

void WifiBackend::register_event_callback(const std::string& name,
                                          std::function<void(const std::string&)> callback) {
    std::lock_guard<std::mutex> lock(event_callbacks_mutex_);
    if (!event_callbacks_.emplace(name, std::move(callback)).second) {
        spdlog::warn("[WifiBackend] Callback '{}' already registered (not replacing)", name);
    }
}

void WifiBackend::dispatch_event(const std::string& event_name, const std::string& data) {
    std::function<void(const std::string&)> cb;
    {
        std::lock_guard<std::mutex> lock(event_callbacks_mutex_);
        auto it = event_callbacks_.find(event_name);
        if (it == event_callbacks_.end()) {
            spdlog::trace("[WifiBackend] No callback registered for '{}'", event_name);
            return;
        }
        cb = it->second;
    }
    spdlog::debug("[WifiBackend] Dispatching '{}'", event_name);
    helix::contain_exceptions("[WifiBackend] callback '" + event_name + "'", [&] { cb(data); });
}

std::unique_ptr<WifiBackend> WifiBackend::create(bool silent) {
    // In test mode, always use mock unless --real-wifi was specified
#ifdef HELIX_ENABLE_MOCKS
    if (get_runtime_config()->should_mock_wifi()) {
        spdlog::debug("[WifiBackend] Test mode: using mock backend");
        auto mock = std::make_unique<WifiBackendMock>();
        mock->set_silent(silent);
        // Non-blocking: mock fires READY immediately from start_async().
        // We intentionally do NOT call it here — the test case explicitly
        // invokes start_async() after registering its READY callback. For
        // production callers, WiFiManager will call start_async() after
        // registering its own event handlers.
        return mock;
    }
#endif

#ifdef HELIX_MACOS_BUILD
    // macOS: Construct CoreWLAN backend and return immediately. The
    // base-class default start_async() falls back to a synchronous start()
    // — acceptable on macOS until we port the async pattern there.
    spdlog::debug("[WifiBackend] Constructing CoreWLAN backend for macOS");
    auto backend = std::make_unique<WifiBackendMacOS>();
    backend->set_silent(silent);
    return backend;
#elif defined(ESP_PLATFORM)
    // Embedded: the platform tree owns the backend (esp_wifi).
    return helix::create_platform_wifi_backend(silent);
#elif defined(HELIX_SANDBOXED_APP_BUILD)
    // Android or iOS app: WiFi managed by the OS, not by us
    spdlog::info("[WifiBackend] App build - WiFi not managed natively");
    return nullptr;
#else
    // Linux: pick between the network daemon (netd), NetworkManager, and
    // wpa_supplicant using CHEAP probes (no subprocess, no socket I/O). The
    // actual initialization happens in the caller via start_async().
    //
    // netd takes exclusive ownership of networking on the firmwares that
    // ship it (driver, supplicant, DHCP, and single-transport enforcement),
    // so it outranks everything: when the daemon is present we must drive
    // the network through it, never around it.
    if (helix::netd::available()) {
        spdlog::debug("[WifiBackend] Selecting netd backend (daemon owns networking){}",
                      silent ? " (silent)" : "");
        auto backend = std::make_unique<WifiBackendNetd>();
        backend->set_silent(silent);
        return backend;
    }

    //
    // Committing to NM requires BOTH the nmcli binary AND a liveness signal
    // for the NM daemon — its runtime directory. Vanilla Pi OS (and
    // Klipper-derived images like RatOS) ship nmcli in the base image but
    // run dhcpcd + wpa_supplicant as the active network stack, so binary
    // presence alone is not sufficient. NM creates /run/NetworkManager when
    // active and removes it when masked/stopped, making a filesystem probe
    // a reliable proxy without forking a subprocess.
    const bool nm_active = helix::net::network_manager_active();

    if (nm_active) {
        spdlog::debug(
            "[WifiBackend] Selecting NetworkManager backend (nmcli + /run/NetworkManager){}",
            silent ? " (silent)" : "");
        auto backend = std::make_unique<WifiBackendNetworkManager>();
        backend->set_silent(silent);
        return backend;
    }

    // Default to wpa_supplicant: either nmcli is missing, or it's installed
    // but the NM daemon is inactive (the common Pi / RatOS case). Going
    // straight here avoids the NM→wpa async fallback, which silently fails
    // when the shared WiFiManager is constructed with silent=true.
    spdlog::debug("[WifiBackend] Selecting wpa_supplicant backend (NetworkManager not active){}",
                  silent ? " (silent)" : "");
    auto backend = std::make_unique<WifiBackendWpaSupplicant>();
    backend->set_silent(silent);
    return backend;
#endif
}
