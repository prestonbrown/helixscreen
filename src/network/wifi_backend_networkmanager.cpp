// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_backend_networkmanager.h"

#include "app_globals.h"
#include "core/log_redact.h"
#include "core/run_capture.h"
#include "helix_thread.h"
#include "spdlog/spdlog.h"
#include "system/child_process.h"

#if !defined(__APPLE__) && !defined(__ANDROID__)
// Linux Implementation: NetworkManager fallback via nmcli

#include "core/file_io.h"
#include "core/http_executor.h"
#include "core/text_io.h"
#include "wifi_5ghz_detection.h"
#include "wifi_country.h"
#include "wifi_link_monitor.h" // parse_proc_net_wireless
#include "wifi_regdomain.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sstream>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

// Lifecycle

WifiBackendNetworkManager::WifiBackendNetworkManager() {
    spdlog::debug("[WifiBackend] Initialized (NetworkManager mode)");
}

WifiBackendNetworkManager::~WifiBackendNetworkManager() {
    spdlog::trace("[WifiBackend] NM destructor called");
    stop();
    // Use fprintf - spdlog may be destroyed during static cleanup
    fprintf(stderr, "[WifiBackend] NetworkManager backend destroyed\n");
}

WiFiError WifiBackendNetworkManager::start() {
    spdlog::debug("[WifiBackend] Starting NetworkManager backend...");

    // Serialize against concurrent start_async() workers. Hold the mutex
    // for the entire startup sequence — including the running_ check AND
    // status_thread_ assignment — so we can never double-spawn the status
    // thread (which would terminate() on the overwritten joinable thread).
    std::lock_guard<std::mutex> start_lock(start_mutex_);

    if (running_) {
        spdlog::debug("[WifiBackend] Already running");
        return WiFiErrorHelper::success();
    }

    WiFiError prereq = check_system_prerequisites();
    daemon_refused_access_.store(prereq.result == WiFiResult::PERMISSION_DENIED);
    if (!prereq.success()) {
        if (is_silent()) {
            spdlog::debug("[WifiBackend] NM pre-flight failed (silent mode): {}",
                          prereq.technical_msg);
        }
        return prereq;
    }

    wifi_interface_ = detect_wifi_interface();
    if (wifi_interface_.empty()) {
        WiFiError err = WiFiErrorHelper::hardware_not_available();
        if (is_silent()) {
            spdlog::debug("[WifiBackend] No WiFi interface found via NM (silent mode)");
        }
        return err;
    }

    spdlog::info("[WifiBackend] NetworkManager WiFi interface: {}", wifi_interface_);
    running_ = true;

    // Reset transition tracking so the first poll after (re)start re-detects the
    // current connection state and re-notifies observers. Critical after a WiFi
    // off/on toggle, which reuses this object (WiFiManager::set_enabled): without
    // the reset a stale prev_connected_=true suppresses the CONNECTED event on
    // NetworkManager auto-reconnect, leaving the icon stale (#1059).
    prev_connected_.store(false);

    // Seed the radio cache from reality rather than leaving it at the
    // optimistic `true` default. is_radio_enabled() is read on the UI thread,
    // so it can never shell out for itself.
    if (std::optional<bool> radio = query_radio_enabled()) {
        radio_enabled_.store(*radio);
        spdlog::debug("[WifiBackend] NM: WiFi radio is {}", *radio ? "on" : "off");
    }

    link_events_ = helix::net::open_kernel_link_events();

    // Start background status polling thread. Wrap — EAGAIN throws ([L083]).
    status_running_ = true;
    try {
        status_thread_ = helix::make_thread(&WifiBackendNetworkManager::status_thread_func, this);
    } catch (const std::system_error& e) {
        spdlog::error("[WifiBackend] Failed to spawn status thread: {}", e.what());
        status_running_ = false;
    }

    country_settable_.store(helix::wifi::regdomain::find_iw() != nullptr &&
                            helix::wifi::regdomain::process_may_set());
    spdlog::debug("[WifiBackend] NM: regulatory country {}",
                  country_settable_.load() ? "settable"
                                           : "not settable (needs iw and CAP_NET_ADMIN)");

    // Compute 5GHz support once (blocking here is fine — only happens at startup)
    if (!supports_5ghz_resolved_) {
        try {
            const std::string props =
                exec_nmcli("-t -f WIFI-PROPERTIES device show " + wifi_interface_);
            // Fallback: try iw if nmcli didn't give us a clear answer
            int iw_exit = -1;
            std::string iw_output;
            if (!wifi_parse_nm_wifi_properties_has_5ghz(props)) {
                iw_output = helix::run_capture("iw phy phy0 info 2>/dev/null", iw_exit);
            }
            const helix::wifi::RadioBands bands =
                helix::wifi::radio_bands(props, iw_exit, iw_output);
            supports_5ghz_cached_ = bands.supports_5ghz;
            known_24ghz_only_ = bands.known_24ghz_only;
        } catch (const std::exception& e) {
            spdlog::warn("[WifiBackend] NM: Error detecting 5GHz support: {}", e.what());
            // Keep cached = false (safe default)
        }
        supports_5ghz_resolved_ = true;
        spdlog::debug("[WifiBackend] NM: 5GHz support: {}", supports_5ghz_cached_.load());
    }

    return WiFiErrorHelper::success();
}

void WifiBackendNetworkManager::start_async() {
    // Non-blocking variant: run start() on a worker thread. Fire READY on
    // success or INIT_FAILED on failure so callers can react without
    // blocking the UI thread on subprocess probing.
    bool expected = false;
    if (!init_in_progress_.compare_exchange_strong(expected, true)) {
        spdlog::debug("[WifiBackend] NM: start_async already in progress");
        return;
    }
    if (running_) {
        init_in_progress_ = false;
        fire_event("READY");
        return;
    }

    // If a previous init thread ever ran, join it before replacing
    if (init_thread_.joinable()) {
        init_thread_.join();
    }

    // Wrap — EAGAIN under thread exhaustion throws std::system_error ([L083]).
    try {
        init_thread_ = helix::make_thread([this]() {
            WiFiError result = start();
            // Fire the event BEFORE clearing init_in_progress_. A handler that
            // synchronously calls start_async() again (e.g. a re-entry via the
            // fallback path) must see init still "in progress" so the new call
            // is serialized against this still-running worker, instead of
            // short-circuiting and racing a joinable init_thread_.
            if (result.success()) {
                fire_event("READY");
            } else {
                fire_event("INIT_FAILED", result.technical_msg);
            }
            init_in_progress_ = false;
        });
    } catch (const std::system_error& e) {
        spdlog::error("[WifiBackend] Failed to spawn init thread: {}", e.what());
        init_in_progress_ = false;
        fire_event("INIT_FAILED", "system busy");
    }
}

void WifiBackendNetworkManager::stop() {
    // Ensure any in-flight async init completes before we tear down, so the
    // init thread can't call start() concurrently with stop().
    if (init_thread_.joinable()) {
        init_thread_.join();
    }

    if (!running_) {
        return;
    }

    spdlog::info("[WifiBackend] Stopping NetworkManager backend");

    scan_active_ = false;
    connect_active_ = false;

    // Stop status polling thread — hold CV mutex to ensure notify
    // is not lost if thread is between lock release and wait_for
    {
        std::lock_guard<std::mutex> lock(status_cv_mutex_);
        status_running_ = false;
    }
    status_cv_.notify_all();
    if (status_thread_.joinable()) {
        status_thread_.join();
    }
    link_events_.reset();

    // Join threads (MUST join, not detach - prevents use-after-free)
    if (scan_thread_.joinable()) {
        scan_thread_.join();
    }
    if (connect_thread_.joinable()) {
        connect_thread_.join();
    }

    running_ = false;
    spdlog::debug("[WifiBackend] NetworkManager backend stopped");
}

bool WifiBackendNetworkManager::is_running() const {
    return running_;
}

// Event System

void WifiBackendNetworkManager::fire_event(const std::string& event_name, const std::string& data) {
    // Single source of truth for the connection-transition tracker: every
    // explicit CONNECTED/DISCONNECTED we emit — from the connect/disconnect
    // paths as well as the status poll — updates prev_connected_ here. This
    // keeps the poll loop from re-firing a duplicate event for a state another
    // path already reported (prestonbrown/helixscreen#1059). It is backend
    // state, not UI state, so it updates whether or not a handler is registered.
    if (event_name == "CONNECTED") {
        prev_connected_.store(true);
    } else if (event_name == "DISCONNECTED") {
        prev_connected_.store(false);
    }

    dispatch_event(event_name, data);
}

// System Prerequisites

std::string WifiBackendNetworkManager::exec_nmcli(const std::string& args) {
    std::string cmd = "nmcli " + args + " 2>/dev/null";
    spdlog::trace("[WifiBackend] NM: exec: {}", cmd);

    int exit_code = -1;
    std::string result = helix::run_capture(cmd, exit_code);

    if (exit_code != 0) {
        spdlog::trace("[WifiBackend] NM: nmcli exited with code {}", exit_code);
    }

    return result;
}

WifiBackendNetworkManager::NmcliResult
WifiBackendNetworkManager::exec_nmcli_full(const std::string& args) {
    // Capture stderr separately via a temp file, keeping stdout clean for parsing
    std::string stderr_file = app_get_runtime_dir() + "/nmcli_stderr_" + std::to_string(getpid());
    std::string cmd = "nmcli " + args + " 2>" + stderr_file;
    spdlog::trace("[WifiBackend] NM: exec_full: {}", cmd);

    NmcliResult nr;
    nr.exit_code = -1;

    nr.stdout_output = helix::run_capture(cmd, nr.exit_code);

    if (auto err = helix::text_io::read_file(stderr_file)) {
        nr.stderr_output = std::move(*err);
    }
    unlink(stderr_file.c_str());

    if (nr.exit_code != 0) {
        spdlog::trace("[WifiBackend] NM: nmcli exited with code {}, stderr: '{}'", nr.exit_code,
                      nr.stderr_output);
    }

    return nr;
}

bool WifiBackendNetworkManager::is_polkit_permission_error(const std::string& stderr_output) {
    if (stderr_output.empty()) {
        return false;
    }

    // Case-insensitive search for common polkit/permission denial indicators
    std::string lower = stderr_output;
    lower = helix::text_io::to_lower(lower);

    return lower.find("not authorized") != std::string::npos ||
           lower.find("permission denied") != std::string::npos ||
           lower.find("insufficient privilege") != std::string::npos ||
           lower.find("org.freedesktop.networkmanager") != std::string::npos ||
           lower.find("polkit") != std::string::npos;
}

WiFiError WifiBackendNetworkManager::check_system_prerequisites() {
    spdlog::debug("[WifiBackend] NM: Checking prerequisites");

    // Check if nmcli is available and NM is running, capturing stderr for diagnostics
    auto result = exec_nmcli_full("-t general status");

    if (result.stdout_output.empty() && result.exit_code != 0) {
        // Check stderr for polkit/permission errors before returning generic failure
        if (is_polkit_permission_error(result.stderr_output)) {
            spdlog::warn("[WifiBackend] NM: Polkit permission denied: {}",
                         helix::redact::names_in_text(result.stderr_output));
            return WiFiError(WiFiResult::PERMISSION_DENIED,
                             "nmcli blocked by polkit: " + result.stderr_output,
                             "Permission denied - unable to manage WiFi",
                             "Re-run the HelixScreen installer, or see Troubleshooting docs");
        }
        return WiFiErrorHelper::service_not_running(
            "NetworkManager (nmcli not available or NM not running)");
    }

    // nmcli general status returns something like:
    // connected:full:enabled:enabled
    // Check that it's not "error" or empty
    if (result.stdout_output.find("error") != std::string::npos) {
        return WiFiErrorHelper::service_not_running(
            "NetworkManager (reported error: " + result.stdout_output + ")");
    }

    spdlog::debug("[WifiBackend] NM: Prerequisites check passed");
    return WiFiErrorHelper::success();
}

std::string WifiBackendNetworkManager::detect_wifi_interface() {
    // nmcli -t -f DEVICE,TYPE device status
    // Output: wlan0:wifi:connected:MyNetwork
    std::string output = exec_nmcli("-t -f DEVICE,TYPE device status");
    if (output.empty()) {
        return "";
    }

    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        auto fields = split_nmcli_fields(line);
        if (fields.size() >= 2 && fields[1] == "wifi") {
            std::string iface = fields[0];
            // SECURITY: Validate interface name to prevent shell injection
            // Interface names should only contain alphanumeric chars, hyphens, underscores
            bool valid = !iface.empty();
            for (char c : iface) {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') {
                    valid = false;
                    break;
                }
            }
            if (!valid) {
                spdlog::warn("[WifiBackend] NM: Suspicious interface name '{}', skipping", iface);
                continue;
            }
            spdlog::debug("[WifiBackend] NM: Detected WiFi interface: {}", iface);
            return iface;
        }
    }

    spdlog::debug("[WifiBackend] NM: No WiFi interface found in NM device list");
    return "";
}

// Scanning

WiFiError WifiBackendNetworkManager::trigger_scan() {
    if (!running_) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    scan_active_ = false;
    if (scan_thread_.joinable()) {
        scan_thread_.join();
    }

    // Launch new scan thread. Wrap — EAGAIN throws ([L083]).
    scan_active_ = true;
    try {
        scan_thread_ = helix::make_thread(&WifiBackendNetworkManager::scan_thread_func, this);
    } catch (const std::system_error& e) {
        spdlog::error("[WifiBackend] Failed to spawn scan thread: {}", e.what());
        scan_active_ = false;
        return WiFiError(WiFiResult::BACKEND_ERROR, "Could not start scan", "system busy");
    }
    request_status_refresh();
    return WiFiErrorHelper::success();
}

void WifiBackendNetworkManager::scan_thread_func() {
    spdlog::debug("[WifiBackend] NM: Scan thread started");

    exec_nmcli("device wifi rescan ifname " + wifi_interface_);

    // Wait for scan to complete (nmcli rescan is async)
    std::this_thread::sleep_for(std::chrono::seconds(2));

    if (!scan_active_) {
        spdlog::debug("[WifiBackend] NM: Scan cancelled");
        return;
    }

    std::string output =
        // FREQ is appended last so a build of nmcli that does not know the field
        // simply yields a shorter row, which parse_scan_output still accepts.
        exec_nmcli("-t -f IN-USE,SSID,SIGNAL,SECURITY,FREQ device wifi list ifname " +
                   wifi_interface_);

    if (!scan_active_) {
        spdlog::debug("[WifiBackend] NM: Scan cancelled after fetch");
        return;
    }

    auto networks = read_scan(output);
    const auto saved = saved_ssids();
    for (auto& net : networks) {
        net.saved = std::find(saved.begin(), saved.end(), net.ssid) != saved.end();
    }

    size_t found_count = 0;
    {
        std::lock_guard<std::mutex> lock(networks_mutex_);
        cached_networks_ = std::move(networks);
        found_count = cached_networks_.size();
    }

    spdlog::debug("[WifiBackend] NM: Scan complete, {} networks found", found_count);

    if (scan_active_) {
        fire_event("SCAN_COMPLETE");
    }
}

std::vector<WiFiNetwork> WifiBackendNetworkManager::read_scan(const std::string& output) {
    auto networks = parse_scan_output(output);
    note_scanned_bands(networks);
    return networks;
}

void WifiBackendNetworkManager::note_scanned_bands(const std::vector<WiFiNetwork>& networks) {
    // A 5 GHz network in the scan proves the radio receives the band,
    // whatever WIFI-PROPERTIES said at start.
    if (!supports_5ghz_cached_ &&
        std::any_of(networks.begin(), networks.end(),
                    [](const WiFiNetwork& net) { return (net.band_mask & WIFI_BAND_5GHZ) != 0; })) {
        supports_5ghz_cached_ = true;
        known_24ghz_only_ = false;
        spdlog::debug("[WifiBackend] NM: 5GHz support detected from scan results");
    }
}

WiFiError WifiBackendNetworkManager::get_scan_results(std::vector<WiFiNetwork>& networks) {
    if (!running_) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::lock_guard<std::mutex> lock(networks_mutex_);
    networks = cached_networks_;
    return WiFiErrorHelper::success();
}

std::vector<std::string>
WifiBackendNetworkManager::parse_wifi_profile_uuids(const std::string& output) {
    std::vector<std::string> uuids;
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        const auto fields = split_nmcli_fields(line);
        if (fields.size() < 2 || fields[0] != "802-11-wireless")
            continue;
        const std::string& uuid = fields[1];
        const bool uuid_shaped =
            !uuid.empty() && uuid.size() <= 36 && std::all_of(uuid.begin(), uuid.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
                       c == '-';
            });
        if (uuid_shaped)
            uuids.push_back(uuid);
    }
    return uuids;
}

std::string WifiBackendNetworkManager::parse_profile_ssid(const std::string& output) {
    static constexpr std::string_view kField = "802-11-wireless.ssid";
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        const auto fields = split_nmcli_fields(line);
        if (fields.size() < 2 || fields[0] != kField)
            continue;
        // A colon nmcli left unescaped split the SSID; join it back.
        std::string ssid = fields[1];
        for (size_t i = 2; i < fields.size(); ++i)
            ssid += ":" + fields[i];
        return ssid;
    }
    return {};
}

std::vector<std::string> WifiBackendNetworkManager::saved_ssids() {
    const auto uuids = parse_wifi_profile_uuids(exec_nmcli("-t -f TYPE,UUID connection show"));
    std::lock_guard<std::mutex> lock(saved_profiles_mutex_);
    std::unordered_map<std::string, std::string> current;
    std::vector<std::string> ssids;
    for (const auto& uuid : uuids) {
        auto known = profile_ssids_.find(uuid);
        std::string ssid = known != profile_ssids_.end()
                               ? known->second
                               : parse_profile_ssid(exec_nmcli(
                                     "-t -f 802-11-wireless.ssid connection show uuid " + uuid));
        if (ssid.empty())
            continue; // read again next time rather than cache a failed read
        ssids.push_back(ssid);
        current.emplace(uuid, std::move(ssid));
    }
    // Deleted profiles drop out of the cache with the list.
    profile_ssids_ = std::move(current);
    return ssids;
}

std::vector<std::string> WifiBackendNetworkManager::saved_profile_uuids(const std::string& ssid) {
    saved_ssids(); // refreshes profile_ssids_
    std::lock_guard<std::mutex> lock(saved_profiles_mutex_);
    std::vector<std::string> uuids;
    for (const auto& [uuid, profile_ssid] : profile_ssids_) {
        if (profile_ssid == ssid) {
            uuids.push_back(uuid);
        }
    }
    return uuids;
}

// Parsing

std::vector<std::string> WifiBackendNetworkManager::split_nmcli_fields(const std::string& line) {
    std::vector<std::string> fields;
    std::string current;

    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            char next = line[i + 1];
            if (next == ':') {
                // Escaped colon - literal ':'
                current += ':';
                ++i;
            } else if (next == '\\') {
                // Escaped backslash - literal '\'
                current += '\\';
                ++i;
            } else {
                // Other escape - keep as-is
                current += line[i];
            }
        } else if (line[i] == ':') {
            fields.push_back(current);
            current.clear();
        } else {
            current += line[i];
        }
    }

    fields.push_back(current);
    return fields;
}

std::vector<WiFiNetwork> WifiBackendNetworkManager::parse_scan_output(const std::string& output) {
    std::vector<WiFiNetwork> networks;
    if (output.empty()) {
        return networks;
    }

    std::istringstream stream(output);
    std::string line;

    while (std::getline(stream, line)) {
        if (line.empty()) {
            continue;
        }

        // nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY,FREQ device wifi list
        // Format: IN-USE:SSID:SIGNAL:SECURITY:FREQ
        // IN-USE is " " or "*"; FREQ looks like "2412 MHz" and may be absent.
        auto fields = split_nmcli_fields(line);
        if (fields.size() < 4) {
            spdlog::trace("[WifiBackend] NM: Skipping malformed scan line ({} fields): {}",
                          fields.size(), line);
            continue;
        }

        // fields[0] = IN-USE (* or space)
        std::string ssid = fields[1];
        std::string signal_str = fields[2];
        std::string security = fields[3];
        std::string freq_str = (fields.size() >= 5) ? fields[4] : "";

        if (ssid.empty()) {
            continue;
        }

        // Parse signal strength (nmcli reports 0-100 percentage directly)
        int signal = 0;
        try {
            signal = std::stoi(signal_str);
        } catch (const std::exception&) {
            spdlog::trace("[WifiBackend] NM: Invalid signal '{}' for SSID '{}'", signal_str,
                          helix::redact::ssid(ssid));
            continue;
        }

        signal = std::max(0, std::min(100, signal));

        bool is_secured = false;
        std::string security_type = "Open";

        if (security.find("WPA3") != std::string::npos) {
            is_secured = true;
            security_type = "WPA3";
        } else if (security.find("WPA2") != std::string::npos) {
            is_secured = true;
            security_type = "WPA2";
        } else if (security.find("WPA") != std::string::npos) {
            is_secured = true;
            security_type = "WPA";
        } else if (security.find("WEP") != std::string::npos) {
            is_secured = true;
            security_type = "WEP";
        } else if (!security.empty() && security != "--") {
            // Unknown but non-empty security
            is_secured = true;
            security_type = security;
        }

        // nmcli renders FREQ as "<n> MHz"; stoi stops at the space.
        int freq_mhz = 0;
        if (!freq_str.empty()) {
            try {
                freq_mhz = std::stoi(freq_str);
            } catch (const std::exception&) {
                spdlog::trace("[WifiBackend] NM: Invalid frequency '{}'", freq_str);
            }
        }

        networks.emplace_back(ssid, signal, is_secured, security_type, freq_mhz);
        // nmcli lists every key management a BSS offers ("WPA2 WPA3" for a
        // transition network), so WPA3 with no WPA1/WPA2 beside it is WPA3-only.
        networks.back().wpa3_only = security.find("WPA3") != std::string::npos &&
                                    security.find("WPA2") == std::string::npos &&
                                    security.find("WPA1") == std::string::npos;
    }

    // Collapse per-BSS rows into one per SSID, keeping the union of their bands
    // so a 5GHz twin that loses on RSSI is still advertised (helixscreen#1189).
    if (networks.size() > 1) {
        size_t raw_count = networks.size();
        networks = wifi_merge_networks_by_ssid(networks);
        if (networks.size() < raw_count) {
            spdlog::debug("[WifiBackend] NM: Deduplicated {} networks to {} unique SSIDs",
                          raw_count, networks.size());
        }
    }

    spdlog::debug("[WifiBackend] NM: Parsed {} networks from scan output", networks.size());
    return networks;
}

// Input Validation

std::string WifiBackendNetworkManager::validate_input(const std::string& input,
                                                      const std::string& field_name) {
    if (input.empty()) {
        spdlog::error("[WifiBackend] NM: Empty {}", field_name);
        return "";
    }

    if (input.length() > 255) {
        spdlog::error("[WifiBackend] NM: {} too long ({} chars)", field_name, input.length());
        return "";
    }

    for (size_t i = 0; i < input.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(input[i]);
        // Reject control chars (0x00-0x1F) and DEL (0x7F)
        if (c < 32 || c == 127) {
            spdlog::error("[WifiBackend] NM: Invalid character in {}: ASCII {}", field_name,
                          static_cast<int>(c));
            return "";
        }
    }

    return input;
}

// Connection Management

WiFiError WifiBackendNetworkManager::connect_network(const std::string& ssid,
                                                     const std::string& password, bool is_hidden) {
    if (!running_) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::string clean_ssid = validate_input(ssid, "SSID");
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS,
                         "SSID contains invalid characters or is empty", "Invalid network name",
                         "Check that the network name is correct");
    }

    if (!password.empty()) {
        std::string clean_pass = validate_input(password, "password");
        if (clean_pass.empty()) {
            return WiFiErrorHelper::authentication_failed(
                ssid + " (password contains invalid characters)");
        }
    }

    spdlog::info("[WifiBackend] NM: Connecting to network '{}'{}", helix::redact::ssid(clean_ssid),
                 is_hidden ? " (hidden)" : "");
    return start_connect(clean_ssid, password, is_hidden, /*saved_join=*/false);
}

WiFiError WifiBackendNetworkManager::connect_saved_network(const std::string& ssid) {
    if (!running_) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }
    const std::string clean_ssid = validate_input(ssid, "SSID");
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS,
                         "SSID contains invalid characters or is empty", "Invalid network name",
                         "Check that the network name is correct");
    }
    const auto saved = saved_ssids();
    if (std::find(saved.begin(), saved.end(), clean_ssid) == saved.end()) {
        return WiFiError(WiFiResult::NOT_SAVED, "No saved NetworkManager profile",
                         "This network is not saved", "Enter the network password");
    }
    spdlog::info("[WifiBackend] NM: Connecting to saved network '{}'",
                 helix::redact::ssid(clean_ssid));
    return start_connect(clean_ssid, "", /*is_hidden=*/false, /*saved_join=*/true);
}

WiFiError WifiBackendNetworkManager::start_connect(const std::string& clean_ssid,
                                                   const std::string& password, bool is_hidden,
                                                   bool saved_join) {
    connect_active_ = false;
    if (connect_thread_.joinable()) {
        connect_thread_.join();
    }

    // Launch connection thread (uses fork/exec for security).
    // Pass SSID/password by value to avoid shared state race conditions.
    // Wrap — EAGAIN throws ([L083]).
    connect_active_ = true;
    connect_in_flight_ = true;
    try {
        connect_thread_ = helix::make_thread(&WifiBackendNetworkManager::connect_thread_func, this,
                                             clean_ssid, password, is_hidden, saved_join);
    } catch (const std::system_error& e) {
        spdlog::error("[WifiBackend] Failed to spawn connect thread: {}", e.what());
        connect_active_ = false;
        connect_in_flight_ = false;
        return WiFiError(WiFiResult::BACKEND_ERROR, "Could not start connect", "system busy");
    }

    return WiFiErrorHelper::success();
}

std::vector<std::string> WifiBackendNetworkManager::connect_argv(const std::string& ssid,
                                                                 const std::string& password,
                                                                 bool is_hidden,
                                                                 const std::string& iface,
                                                                 const std::string& profile_name) {
    std::vector<std::string> argv = {"device", "wifi", "connect", ssid};
    if (!password.empty()) {
        argv.push_back("password");
        argv.push_back(password);
    }
    if (is_hidden) {
        argv.push_back("hidden");
        argv.push_back("yes");
    }
    if (!profile_name.empty()) {
        argv.push_back("name");
        argv.push_back(profile_name);
    }
    argv.push_back("ifname");
    argv.push_back(iface);
    return argv;
}

WifiBackendNetworkManager::ConnectAttempt
WifiBackendNetworkManager::try_nmcli_connect(const std::string& ssid, const std::string& password,
                                             bool is_hidden, const std::string& profile_name,
                                             std::chrono::milliseconds timeout) {
    return run_nmcli(connect_argv(ssid, password, is_hidden, wifi_interface_, profile_name),
                     timeout);
}

WifiBackendNetworkManager::ConnectAttempt
WifiBackendNetworkManager::run_nmcli(const std::vector<std::string>& args,
                                     std::chrono::milliseconds timeout, bool cancellable) {
    ConnectAttempt result;

    // SECURITY: argv, no shell, so SSID/password can't be interpreted by sh.
    // stderr is captured so the caller can distinguish failure modes
    // (polkit denial, stale-profile key-mgmt error, etc.).
    std::vector<std::string> argv = {"nmcli"};
    argv.insert(argv.end(), args.begin(), args.end());

    helix::CaptureOptions options;
    options.capture_stdout = false;
    options.capture_stderr = true;
    options.poll_interval = std::chrono::milliseconds(100);
    options.keep_waiting = [this, cancellable] { return !cancellable || connect_active_.load(); };
    const helix::ChildCapture nmcli = helix::run_child_capture(argv, timeout, options);
    if (!nmcli.started) {
        spdlog::error("[WifiBackend] NM: could not start nmcli: {}", strerror(nmcli.start_errno));
        return result; // exit_code stays -1
    }

    switch (nmcli.wait.outcome) {
    case helix::ChildWaitOutcome::Cancelled:
        spdlog::debug("[WifiBackend] NM: Connect cancelled");
        return result; // caller will see !connect_active_ and bail
    case helix::ChildWaitOutcome::WaitFailed:
        spdlog::error("[WifiBackend] NM: waitpid error: {}", strerror(nmcli.wait.wait_errno));
        return result;
    case helix::ChildWaitOutcome::TimedOut:
        result.timed_out = true;
        break;
    case helix::ChildWaitOutcome::Exited:
        break;
    }

    result.stderr_out = nmcli.output;
    result.exit_code = nmcli.wait.exit_code();
    return result;
}

std::optional<WifiBackendNetworkManager::SavedKey>
WifiBackendNetworkManager::updatable_profile(const std::vector<std::string>& uuids) {
    if (uuids.empty()) {
        return std::nullopt;
    }
    const NmcliResult active = exec_nmcli_full("-t -f UUID,DEVICE connection show --active");
    if (active.exit_code != 0) {
        return std::nullopt;
    }
    auto active_on = parse_terse_fields(active.stdout_output);
    // The profile this radio has up is the one in use, so it goes first.
    std::vector<std::string> ordered = uuids;
    std::stable_partition(ordered.begin(), ordered.end(), [&](const std::string& uuid) {
        return active_on[uuid] == wifi_interface_;
    });
    for (const auto& uuid : ordered) {
        if (!active_on[uuid].empty() && active_on[uuid] != wifi_interface_) {
            continue; // up on another radio
        }
        const std::string show = " connection show uuid " + uuid;
        auto fields =
            parse_terse_fields(exec_nmcli(std::string("-t -f ") + kProfileSettingFields + show));
        const std::string key_mgmt = fields["802-11-wireless-security.key-mgmt"];
        const std::string mode = fields["802-11-wireless.mode"];
        const std::string bound = fields["connection.interface-name"];
        // A client profile of this radio with a personal key stored in it.
        if ((key_mgmt != "wpa-psk" && key_mgmt != "sae") ||
            fields["802-11-wireless-security.psk-flags"] != "0" ||
            (!mode.empty() && mode != "infrastructure") ||
            (!bound.empty() && bound != wifi_interface_)) {
            continue;
        }
        // A key that cannot be read cannot be put back, so it is not replaced.
        NmcliResult key = exec_nmcli_full("-e no -s -g 802-11-wireless-security.psk" + show);
        if (!key.stdout_output.empty() && key.stdout_output.back() == '\n') {
            key.stdout_output.pop_back();
        }
        if (key.exit_code == 0 && !key.stdout_output.empty()) {
            return SavedKey{uuid, key.stdout_output};
        }
    }
    return std::nullopt;
}

WifiBackendNetworkManager::ConnectAttempt
WifiBackendNetworkManager::set_profile_key(const std::string& uuid, const std::string& psk,
                                           bool temporary) {
    std::vector<std::string> args = {
        "connection", "modify", "uuid", uuid, "802-11-wireless-security.psk", psk};
    if (temporary) {
        args.insert(args.begin() + 2, "--temporary");
    }
    // A write to disk finishes even when the join is canceled.
    return run_nmcli(args, std::chrono::seconds(10), /*cancellable=*/temporary);
}

bool WifiBackendNetworkManager::past_association(const std::string& uuid) {
    const NmcliResult device = exec_nmcli_full("-t -f GENERAL device show " + wifi_interface_);
    const NmcliResult active = exec_nmcli_full("-t -f UUID,DEVICE connection show --active");
    const int state =
        std::atoi(parse_terse_fields(device.stdout_output)["GENERAL.STATE"].c_str()); // "70 (...)"
    if (device.exit_code != 0 || active.exit_code != 0 || state == 0) {
        return true;
    }
    // 70 to 100 is getting an address up to activated; above that is teardown.
    return state >= 70 && state <= 100 &&
           parse_terse_fields(active.stdout_output)[uuid] == wifi_interface_;
}

bool WifiBackendNetworkManager::delete_connection_profile(const char* selector,
                                                          const std::string& value) {
    // SECURITY: argv, so profile_id (SSID-derived) can't be shell-interpreted.
    helix::CaptureOptions options;
    options.capture_stdout = false;
    const helix::ChildCapture nmcli = helix::run_child_capture(
        {"nmcli", "connection", "delete", selector, value}, helix::kNoChildTimeout, options);
    return nmcli.exit_code() == 0;
}

WifiBackendNetworkManager::JoinCheck
WifiBackendNetworkManager::join_held(const std::string& ssid,
                                     std::chrono::steady_clock::time_point deadline) {
    deadline = std::min(deadline, std::chrono::steady_clock::now() + join_settle_time_);
    auto on_network = [this, &ssid](const ConnectionStatus& status) {
        if (!status.connected) {
            return false;
        }
        if (status.ssid == ssid) {
            return true;
        }
        // A hidden network can be listed without its SSID, leaving the
        // profile's name in the status, so ask whose profile is up.
        const auto active =
            parse_terse_fields(exec_nmcli("-t -f UUID,DEVICE connection show --active"));
        for (const auto& uuid : saved_profile_uuids(ssid)) {
            const auto it = active.find(uuid);
            if (it != active.end() && it->second == wifi_interface_) {
                return true;
            }
        }
        return false;
    };

    JoinWatch watch{deadline, join_confirm_span_};
    while (connect_active_) {
        std::optional<bool> reading;
        if (const auto status = poll_status_now()) {
            reading = on_network(*status);
        }
        if (const auto answer = watch.take(reading, std::chrono::steady_clock::now())) {
            return *answer;
        }
        // In slices, so a cancel or shutdown does not wait out the span.
        while (connect_active_ && std::chrono::steady_clock::now() < watch.next) {
            std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
                watch.next - std::chrono::steady_clock::now(), std::chrono::milliseconds(100)));
        }
    }
    return JoinCheck::UNCONFIRMED; // Canceled: the caller drops the answer.
}

std::optional<WifiBackendNetworkManager::JoinCheck>
WifiBackendNetworkManager::JoinWatch::take(std::optional<bool> on_network,
                                           std::chrono::steady_clock::time_point now) {
    if (on_network) {
        state_read = true;
        if (!*on_network) {
            good_since.reset();
        } else if (!good_since) {
            good_since = now;
        } else if (now - *good_since >= confirm_span) {
            return JoinCheck::HELD;
        }
    }
    next = good_since ? *good_since + confirm_span : now;
    // A reading that was not good is never followed by another at once.
    if (!on_network.value_or(false)) {
        next = std::max(next, now + std::chrono::milliseconds(250));
    }
    if (now >= deadline || (good_since && next > deadline)) {
        return good_since || !state_read ? JoinCheck::UNCONFIRMED : JoinCheck::NOT_HELD;
    }
    return std::nullopt;
}

void WifiBackendNetworkManager::connect_thread_func(std::string ssid, std::string password,
                                                    bool is_hidden, bool saved_join) {
    spdlog::debug("[WifiBackend] NM: Connect thread started for '{}'", helix::redact::ssid(ssid));
    // Cleared on every way out, so polls announce a link again once nmcli has spoken.
    struct InFlight {
        std::atomic<bool>& flag;
        ~InFlight() {
            flag = false;
        }
    } in_flight{connect_in_flight_};

    const auto join_start = std::chrono::steady_clock::now();
    // Read before the join: nmcli saves a profile for a network it has never
    // joined even when that join fails.
    const std::vector<std::string> old_profiles =
        (saved_join || password.empty()) ? std::vector<std::string>{} : saved_profile_uuids(ssid);
    // The last moment to check a join and still answer inside the manager's 45 s.
    const auto confirm_deadline = join_start + std::chrono::seconds(43);

    // A saved profile gets the typed key alone and is brought up, so the rest
    // of it stays. nmcli 1.50 to 1.54 cannot do this in `device wifi connect`:
    // it replaces the whole security setting and NetworkManager refuses it.
    // The typed key goes to memory only until it is known to work, so a power
    // cut or an exit mid-join leaves the old one on disk.
    ConnectAttempt attempt;
    bool updated = false;
    const std::optional<SavedKey> saved = updatable_profile(old_profiles);
    if (saved && connect_active_) {
        updated = set_profile_key(saved->uuid, password, /*temporary=*/true).exit_code == 0;
        bool keep = false;
        if (updated && connect_active_) {
            attempt =
                run_nmcli({"connection", "up", "uuid", saved->uuid, "ifname", wifi_interface_},
                          std::chrono::seconds(30));
            keep = attempt.exit_code == 0 && !attempt.timed_out;
            // A slow DHCP or a cancel can end nmcli after the key was accepted.
            if (!keep && (attempt.timed_out || !connect_active_)) {
                keep = past_association(saved->uuid);
            }
            if (keep && attempt.timed_out && join_held(ssid, confirm_deadline) == JoinCheck::HELD) {
                attempt = ConnectAttempt{0, false, ""};
            }
        }
        if (set_profile_key(saved->uuid, keep ? password : saved->psk, /*temporary=*/false)
                .exit_code != 0) {
            spdlog::warn("[WifiBackend] NM: Could not save the key for '{}'",
                         helix::redact::ssid(ssid));
        }
    }
    if (!updated && connect_active_) {
        attempt = try_nmcli_connect(ssid, password, is_hidden);
    }

    if (!connect_active_) {
        return;
    }

    // A profile saved without key-mgmt takes the password but not the join:
    //   Error: 802-11-wireless-security.key-mgmt: property is missing.
    // Self-heal once: delete such a profile and retry. nmcli 1.50 to 1.54 says
    // the same of a good profile, so one that names its key-mgmt, or has
    // settings of its own, stays.
    auto looks_like_stale_profile = [](const std::string& err) {
        return err.find("key-mgmt") != std::string::npos &&
               err.find("property is missing") != std::string::npos;
    };

    bool retried = false;
    std::vector<std::string> stale;
    // A saved join has no password to retry with, so deleting its profile
    // would only lose the stored secret.
    if (!saved_join && attempt.exit_code != 0 && !attempt.timed_out &&
        looks_like_stale_profile(attempt.stderr_out) &&
        replaceable_profiles(old_profiles, stale, /*malformed_only=*/true)) {
        for (const auto& uuid : stale) {
            retried = delete_connection_profile("uuid", uuid) || retried;
        }
        if (retried) {
            spdlog::warn("[WifiBackend] NM: Deleted stale profile for '{}' (key-mgmt missing), "
                         "retrying connect",
                         helix::redact::ssid(ssid));
            attempt = try_nmcli_connect(ssid, password, is_hidden);
            if (!connect_active_) {
                return;
            }
        }
    }

    // nmcli writes a typed password into the profile it already holds for the
    // SSID and keeps that profile's other settings (security type, band). A
    // network that changed since then fails however right the password is, so
    // a failed typed join is tried once more on a new profile of its own name.
    // The old profiles go only once that join works; a failed one leaves them.
    // A profile carrying IPv4 settings of its own (a static address) is never
    // replaced, so its network gets no retry. The manager gives up on a join
    // after 45 s, so the retry gets what is left of a 40 s budget, or none.
    constexpr auto kJoinBudget = std::chrono::seconds(40);
    constexpr auto kMinRetryTime = std::chrono::seconds(10);
    std::optional<JoinCheck> held;
    if (!retried && !old_profiles.empty() && may_retry_on_fresh_profile(attempt)) {
        std::vector<std::string> replaced;
        const bool replaceable = replaceable_profiles(old_profiles, replaced);
        if (!connect_active_) {
            return;
        }
        const auto retry_time = std::chrono::duration_cast<std::chrono::milliseconds>(
            kJoinBudget - (std::chrono::steady_clock::now() - join_start));
        if (!replaceable) {
            spdlog::info("[WifiBackend] NM: '{}' has a profile with its own IPv4 settings; "
                         "not retrying on a new one",
                         helix::redact::ssid(ssid));
        } else if (!replaced.empty() && retry_time >= kMinRetryTime) {
            const std::string fresh_name =
                "HelixScreen " + ssid + " " + std::to_string(std::time(nullptr));
            spdlog::warn("[WifiBackend] NM: Join to '{}' failed on its saved profile; "
                         "retrying once on a new one",
                         helix::redact::ssid(ssid));
            ConnectAttempt fresh =
                try_nmcli_connect(ssid, password, is_hidden, fresh_name, retry_time);
            if (fresh.exit_code == 0) {
                attempt = fresh;
                held = join_held(ssid, confirm_deadline);
            }
            // Only a confirmed join costs the old profiles; an unconfirmed one
            // keeps both.
            if (held == JoinCheck::HELD && connect_active_) {
                size_t deleted = 0;
                for (const auto& uuid : replaced) {
                    deleted += delete_connection_profile("uuid", uuid) ? 1 : 0;
                }
                spdlog::info("[WifiBackend] NM: '{}' joined on a new profile; replaced {} of "
                             "{} old profile(s)",
                             helix::redact::ssid(ssid), deleted, replaced.size());
            } else if (fresh.exit_code != 0 || (held == JoinCheck::NOT_HELD && connect_active_)) {
                // nmcli keeps a profile it made for a join that failed or did
                // not hold.
                delete_connection_profile("id", fresh_name);
            }
            if (!connect_active_) {
                return; // canceled: the old profiles stay
            }
        }
    }

    if (attempt.timed_out) {
        spdlog::warn("[WifiBackend] NM: Connection to '{}' timed out", helix::redact::ssid(ssid));
        if (saved_join) {
            fire_event("CONNECT_FAILED", helix::wifi::wifi_connect_failed_event_data(
                                             WiFiResult::TIMEOUT, "Connection timed out"));
        } else {
            fire_event("DISCONNECTED", "Connection timed out");
        }
        request_status_refresh();
        return;
    }

    if (attempt.exit_code == 0) {
        if (!held) {
            held = join_held(ssid, confirm_deadline);
        }
        if (!connect_active_) {
            return;
        }
        if (*held != JoinCheck::NOT_HELD) {
            spdlog::info("[WifiBackend] NM: Connected to '{}'", helix::redact::ssid(ssid));
            fire_event("CONNECTED", helix::wifi::wifi_connected_event_data(ssid));
        } else {
            // No reason was given, so none is claimed: least of all a wrong password.
            spdlog::warn("[WifiBackend] NM: nmcli joined '{}' but {} is not on it",
                         helix::redact::ssid(ssid), wifi_interface_);
            fire_event("CONNECT_FAILED", helix::wifi::wifi_connect_failed_event_data(
                                             WiFiResult::CONNECTION_FAILED, ""));
        }
        request_status_refresh();
        return;
    }

    // Failure path
    if (is_polkit_permission_error(attempt.stderr_out)) {
        spdlog::warn("[WifiBackend] NM: Permission denied connecting to '{}': {}",
                     helix::redact::ssid(ssid),
                     helix::redact::names_in_text(attempt.stderr_out, ssid));
        static constexpr const char* kPermissionDenied =
            "Permission denied - check WiFi permissions. Re-run the HelixScreen "
            "installer, or see Troubleshooting docs";
        // A saved join has no password to ask for: a denial stays a denial.
        if (saved_join) {
            fire_event("CONNECT_FAILED", helix::wifi::wifi_connect_failed_event_data(
                                             WiFiResult::PERMISSION_DENIED, kPermissionDenied));
        } else {
            fire_event("AUTH_FAILED", kPermissionDenied);
        }
        request_status_refresh();
        return;
    }

    spdlog::warn("[WifiBackend] NM: Connection to '{}' failed (exit code {}{})",
                 helix::redact::ssid(ssid), attempt.exit_code,
                 attempt.stderr_out.empty()
                     ? ""
                     : ", stderr: " + helix::redact::names_in_text(attempt.stderr_out, ssid));
    // A saved join reports what failed: a rejected key asks for a new
    // password, anything else stays its own error.
    if (saved_join) {
        const WiFiResult result = saved_join_failure(attempt.stderr_out);
        if (result == WiFiResult::AUTHENTICATION_FAILED) {
            fire_event("AUTH_FAILED", "Connection failed");
        } else {
            fire_event("CONNECT_FAILED",
                       helix::wifi::wifi_connect_failed_event_data(
                           result, helix::redact::names_in_text(attempt.stderr_out, ssid)));
        }
        request_status_refresh();
        return;
    }
    // nmcli exit code 10 = connection timeout; doesn't cleanly distinguish auth
    // failure. Fire AUTH_FAILED as the best guess for secured networks.
    if (!password.empty()) {
        fire_event("AUTH_FAILED", "Connection failed");
    } else {
        fire_event("DISCONNECTED", "Connection failed");
    }
    request_status_refresh();
}

std::map<std::string, std::string>
WifiBackendNetworkManager::parse_terse_fields(const std::string& output) {
    std::map<std::string, std::string> fields;
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        const auto parts = split_nmcli_fields(line);
        if (parts.size() < 2) {
            continue;
        }
        std::string value = parts[1];
        for (size_t i = 2; i < parts.size(); ++i) {
            value += ":" + parts[i];
        }
        fields[parts[0]] = value;
    }
    return fields;
}

bool WifiBackendNetworkManager::profile_holds_own_settings(
    const std::map<std::string, std::string>& fields) {
    auto value = [&fields](const char* key) {
        const auto it = fields.find(key);
        return it == fields.end() ? std::string() : it->second;
    };
    // Enterprise credentials are nothing a new profile could be given.
    const std::string key_mgmt = value("802-11-wireless-security.key-mgmt");
    if (key_mgmt.rfind("wpa-eap", 0) == 0 || key_mgmt == "ieee8021x") {
        return true;
    }
    for (const char* key :
         {"ipv4.addresses", "ipv4.gateway", "ipv4.dns", "ipv4.routes", "ipv6.addresses"}) {
        if (!value(key).empty()) {
            return true;
        }
    }
    const std::string v4 = value("ipv4.method");
    const std::string v6 = value("ipv6.method");
    const std::string mac = value("802-11-wireless.cloned-mac-address");
    const std::string priority = value("connection.autoconnect-priority");
    return (v4 != "auto" && !v4.empty()) || v6 == "manual" ||
           (!mac.empty() && mac != "permanent" && mac != "preserve") ||
           value("connection.autoconnect") == "no" || (!priority.empty() && priority != "0");
}

bool WifiBackendNetworkManager::replaceable_profiles(const std::vector<std::string>& uuids,
                                                     std::vector<std::string>& replaced,
                                                     bool malformed_only) {
    replaced.clear();
    const NmcliResult active = exec_nmcli_full("-t -f UUID,DEVICE connection show --active");
    if (active.exit_code != 0) {
        return false;
    }
    const auto active_on = parse_terse_fields(active.stdout_output);
    for (const auto& uuid : uuids) {
        const NmcliResult read = exec_nmcli_full(std::string("-t -f ") + kProfileSettingFields +
                                                 " connection show uuid " + uuid);
        const auto fields = parse_terse_fields(read.stdout_output);
        if (read.exit_code != 0 || fields.count("ipv4.method") == 0) {
            return false; // unread is not "no settings of its own"
        }
        const auto bound = fields.find("connection.interface-name");
        const auto device = active_on.find(uuid);
        if ((bound != fields.end() && !bound->second.empty() && bound->second != wifi_interface_) ||
            (device != active_on.end() && device->second != wifi_interface_)) {
            continue; // another radio's profile: neither ours to replace nor in the way
        }
        if (profile_holds_own_settings(fields) ||
            (malformed_only && fields.count("802-11-wireless-security.key-mgmt") != 0)) {
            return false;
        }
        replaced.push_back(uuid);
    }
    return true;
}

bool WifiBackendNetworkManager::may_retry_on_fresh_profile(const ConnectAttempt& attempt) {
    // nmcli exit codes: 2 bad input, 8 NetworkManager not running, 10 no such
    // network; 127 is nmcli that could not exec and -1 one that never started (missing,
    // or a fork or pipe failure) or could not be waited for.
    // In none of them did nmcli try the network.
    if (attempt.timed_out || attempt.exit_code <= 0 || attempt.exit_code == 2 ||
        attempt.exit_code == 8 || attempt.exit_code == 10 || attempt.exit_code == 127) {
        return false;
    }
    return !is_polkit_permission_error(attempt.stderr_out) &&
           attempt.stderr_out.find("No network with SSID") == std::string::npos;
}

WiFiResult WifiBackendNetworkManager::saved_join_failure(const std::string& nmcli_stderr) {
    // "Secrets were required, but not provided": the stored secret was refused
    // or is missing, which a new password answers.
    if (nmcli_stderr.find("Secrets were required") != std::string::npos ||
        nmcli_stderr.find("802-11-wireless-security") != std::string::npos) {
        return WiFiResult::AUTHENTICATION_FAILED;
    }
    if (nmcli_stderr.find("No network with SSID") != std::string::npos) {
        return WiFiResult::NETWORK_NOT_FOUND;
    }
    return WiFiResult::CONNECTION_FAILED;
}

WiFiError WifiBackendNetworkManager::disconnect_network() {
    if (!running_) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    spdlog::info("[WifiBackend] NM: Disconnecting from WiFi");

    // Ends a join still running, so it neither lands nor reports afterwards.
    // Its nmcli is gone before the disconnect, or it could activate after it.
    connect_active_ = false;
    if (connect_thread_.joinable()) {
        connect_thread_.join();
    }

    std::string result = exec_nmcli("device disconnect " + wifi_interface_);

    // nmcli reports success even if already disconnected
    spdlog::debug("[WifiBackend] NM: Disconnect result: {}", result);
    fire_event("DISCONNECTED");
    request_status_refresh();
    return WiFiErrorHelper::success();
}

// Radio power

std::optional<bool> WifiBackendNetworkManager::query_radio_enabled() {
    return wifi_parse_nm_radio_state(exec_nmcli("radio wifi"));
}

WiFiError WifiBackendNetworkManager::set_radio_enabled(bool on) {
    if (!running_) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    // `nmcli radio wifi on|off` is NetworkManager's own rfkill soft-block, so
    // it stops association without taking the interface down — the one thing
    // WifiBackend::set_radio_enabled() forbids, because a downed interface
    // strands a WiFi-only printer.
    spdlog::info("[WifiBackend] NM: Setting WiFi radio {}", on ? "on" : "off");
    exec_nmcli(std::string("radio wifi ") + (on ? "on" : "off"));

    // Trust the read-back, not the command's exit status: nmcli exits 0 for a
    // request polkit silently refused. Without this, the UI would flip the
    // switch and the radio would stay where it was.
    std::optional<bool> observed = query_radio_enabled();
    if (!observed.has_value()) {
        return WiFiError(WiFiResult::BACKEND_ERROR,
                         "nmcli radio wifi returned no usable state after the change",
                         on ? "Could not turn WiFi radio on" : "Could not turn WiFi radio off");
    }

    radio_enabled_.store(*observed);
    if (*observed != on) {
        return WiFiError(WiFiResult::PERMISSION_DENIED,
                         std::string("nmcli refused to turn the WiFi radio ") + (on ? "on" : "off"),
                         on ? "Could not turn WiFi radio on" : "Could not turn WiFi radio off");
    }

    // A radio that just came back on may reassociate; a radio that just went
    // off must stop reporting a connection. Either way the cached status is
    // stale now.
    request_status_refresh();
    return WiFiErrorHelper::success();
}

bool WifiBackendNetworkManager::is_radio_enabled() const {
    return radio_enabled_.load();
}

// Regulatory Country

bool WifiBackendNetworkManager::supports_country() const {
    return country_settable_.load();
}

WiFiError WifiBackendNetworkManager::get_country(std::string& code) {
    code.clear();
    if (!helix::wifi::regdomain::find_iw()) {
        return WiFiError(WiFiResult::NOT_SUPPORTED, "iw not installed");
    }
    const auto country = helix::wifi::regdomain::read_country();
    if (!country) {
        return WiFiError(WiFiResult::BACKEND_ERROR, "iw reg get failed");
    }
    code = *country;
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendNetworkManager::set_country(const std::string& code) {
    const std::string clean = helix::wifi::country::normalize(code);
    if (clean.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "Not an ISO 3166-1 alpha-2 country");
    }
    const char* iw = helix::wifi::regdomain::find_iw();
    if (!iw) {
        return WiFiError(WiFiResult::NOT_SUPPORTED, "iw not installed");
    }
    int exit_code = -1;
    helix::wifi::regdomain::exec_iw(iw, "reg set " + clean, exit_code);
    if (exit_code != 0) {
        // iw reg set needs CAP_NET_ADMIN; without it the kernel refuses.
        return WiFiError(WiFiResult::PERMISSION_DENIED,
                         "iw reg set " + clean + " exited " + std::to_string(exit_code));
    }
    // The kernel applies the request asynchronously; read it back before
    // reporting success, as set_radio_enabled() does.
    constexpr int kReadbackAttempts = 5;
    std::string now;
    for (int i = 0; i < kReadbackAttempts; ++i) {
        if (get_country(now).success() && now == clean) {
            spdlog::info("[WifiBackend] NM: Country set to {}", clean);
            request_status_refresh();
            fire_event("REGDOM_CHANGE", "alpha2=" + clean);
            return WiFiErrorHelper::success();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return WiFiError(WiFiResult::BACKEND_ERROR,
                     "Regulatory domain still '" + now + "' after iw reg set " + clean);
}

// Status

WifiBackend::ConnectionStatus WifiBackendNetworkManager::get_status() {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return cached_status_;
}

std::optional<WifiBackend::ConnectionStatus> WifiBackendNetworkManager::poll_status_now() {
    ConnectionStatus status = {};
    status.connected = false;
    status.signal_strength = 0;

    // Query GENERAL fields from device show for state, MAC, connection profile.
    // Note: WIFI.SSID is NOT a valid field for "device show" — it causes the
    // entire query to fail. The actual SSID must come from "device wifi list".
    std::string dev_info = exec_nmcli("-t -f GENERAL device show " + wifi_interface_);
    if (dev_info.empty()) {
        // Empty output means the nmcli/popen call itself failed (an existing but
        // disconnected interface still reports GENERAL.STATE). Signal an
        // indeterminate poll so the caller keeps the last-known status rather
        // than treating a transient failure as a disconnect (#1059).
        return std::nullopt;
    }

    std::istringstream stream(dev_info);
    std::string line;
    bool getting_ipv4 = false;

    while (std::getline(stream, line)) {
        auto fields = split_nmcli_fields(line);
        if (fields.size() < 2) {
            continue;
        }

        if (fields[0] == "GENERAL.STATE") {
            const helix::wifi::NmDeviceState state =
                helix::wifi::wifi_parse_nm_device_state(fields[1]);
            status.connected = state.connected;
            getting_ipv4 = state.getting_ipv4;
        } else if (fields[0] == "GENERAL.HWADDR") {
            // nmcli doesn't escape colons in MAC addresses even in -t mode,
            // so split_nmcli_fields splits "2C:CF:67:2B:3C:01" into multiple fields.
            // Rejoin all fields after the key with ':' to reconstruct the MAC.
            std::string mac;
            for (size_t i = 1; i < fields.size(); ++i) {
                if (!mac.empty())
                    mac += ':';
                mac += fields[i];
            }
            status.mac_address = mac;
        } else if (fields[0] == "GENERAL.CONNECTION") {
            // NM profile name — used as fallback SSID if wifi list lookup fails
            if (fields[1] != "--") {
                status.ssid = fields[1];
            }
        }
    }

    // If connected, get SSID + signal from wifi list, and IP from device show.
    // GENERAL.CONNECTION gives the NM profile name which can be "preconfigured"
    // or other non-SSID values. The wifi list gives the real broadcast SSID.
    if (status.connected) {
        // Get actual SSID and signal from the IN-USE network in wifi list
        // From NetworkManager's cache: a status read must not wait out a scan.
        const std::string list =
            "-t -f IN-USE,SSID,SIGNAL device wifi list ifname " + wifi_interface_;
        std::string wifi_info;
        if (list_rescan_option_) {
            int exit_code = -1;
            wifi_info = helix::run_capture("nmcli " + list + " --rescan no 2>/dev/null", exit_code);
            // 2 is nmcli's usage error. Any other failure says nothing about
            // the option.
            if (exit_code == 2) {
                list_rescan_option_ = false;
            }
        }
        if (!list_rescan_option_) {
            wifi_info = exec_nmcli(list);
        }
        if (!wifi_info.empty()) {
            std::istringstream wifi_stream(wifi_info);
            std::string wifi_line;
            while (std::getline(wifi_stream, wifi_line)) {
                auto wifi_fields = split_nmcli_fields(wifi_line);
                if (wifi_fields.size() >= 3 && wifi_fields[0] == "*") {
                    if (!wifi_fields[1].empty()) {
                        status.ssid = wifi_fields[1];
                    }
                    try {
                        status.signal_strength =
                            std::max(0, std::min(100, std::stoi(wifi_fields[2])));
                    } catch (...) {
                    }
                    break;
                }
            }
        }

        // Get IP address from device show (uses validated wifi_interface_)
        std::string ip_info = exec_nmcli("-t -f IP4.ADDRESS device show " + wifi_interface_);
        if (!ip_info.empty()) {
            std::istringstream ip_stream(ip_info);
            std::string ip_line;
            while (std::getline(ip_stream, ip_line)) {
                auto ip_fields = split_nmcli_fields(ip_line);
                if (ip_fields.size() >= 2 &&
                    ip_fields[0].find("IP4.ADDRESS") != std::string::npos) {
                    // Value is like "192.168.1.100/24"
                    std::string ip = ip_fields[1];
                    size_t slash = ip.find('/');
                    if (slash != std::string::npos) {
                        ip = ip.substr(0, slash);
                    }
                    status.ip_address = ip;
                    break;
                }
            }
        }
    }

    // An address NM already holds in state 70 (a static one) is not pending.
    status.awaiting_ipv4 = getting_ipv4 && status.ip_address.empty();

    spdlog::trace("[WifiBackend] NM: Status: connected={} ssid='{}' ip='{}' awaiting_ipv4={} "
                  "signal={}%",
                  status.connected, helix::redact::ssid(status.ssid), status.ip_address,
                  status.awaiting_ipv4, status.signal_strength);

    return status;
}

bool WifiBackendNetworkManager::radio_known_24ghz_only() const {
    return known_24ghz_only_;
}

bool WifiBackendNetworkManager::supports_5ghz() const {
    return supports_5ghz_cached_;
}

// Background Status Polling

bool WifiBackendNetworkManager::status_read_due(bool requested, bool link_event, bool awaiting_ipv4,
                                                bool unsettled,
                                                std::chrono::milliseconds since_read) {
    if (requested || link_event) {
        return true;
    }
    if (awaiting_ipv4) {
        return since_read >= kAwaitingIpv4ReadInterval;
    }
    return since_read >= (unsettled ? kUnsettledReadInterval : kQuietReadInterval);
}

void WifiBackendNetworkManager::status_thread_func() {
    spdlog::debug("[WifiBackend] NM: Status polling thread started");

    using Clock = std::chrono::steady_clock;
    // How often a wait drains the kernel's link events. It also spaces out
    // reads when events keep coming, since each check follows a full read.
    constexpr auto kLinkEventCheckInterval = std::chrono::milliseconds(200);
    constexpr auto kSignalInterval = std::chrono::seconds(5);

    // Between reads the signal follows /proc/net/wireless. That table takes the
    // kernel's network lock, which a hung driver can hold, so it is read on the
    // kernel lane and this thread stays joinable. The job owns the probe alone.
    struct SignalProbe {
        std::atomic<bool> busy{false};
        std::atomic<int> dbm{0}; ///< 0 = no new sample
    };
    const auto probe = std::make_shared<SignalProbe>();
    auto sample_signal = [this, &probe]() {
        auto& lane = helix::http::HttpExecutor::kernel();
        if (!lane.running() || probe->busy.exchange(true)) {
            return;
        }
        lane.submit([probe, iface = wifi_interface_]() {
            if (const auto table = helix::text_io::read_file("/proc/net/wireless")) {
                const auto row = helix::parse_proc_net_wireless(*table, iface);
                if (row && row->rssi_dbm) {
                    probe->dbm = *row->rssi_dbm;
                }
            }
            probe->busy = false;
        });
    };

    Clock::time_point last_wake = Clock::now();
    while (status_running_) {
        // A request made during the read below stays set for the next one.
        status_refresh_requested_ = false;

        // nullopt = the read itself failed (transient nmcli/popen error); keep
        // the last-known status and skip event firing so a hiccup doesn't flip
        // the UI to Disconnected (#1059).
        std::optional<ConnectionStatus> polled;
        bool failed = false;
        if (running_) {
            polled = poll_status_now();
            // Pick up a radio state someone changed behind our back (nmcli,
            // a hardware kill switch, another UI). Keep the last-known value
            // when the query is inconclusive.
            const std::optional<bool> radio = query_radio_enabled();
            if (radio) {
                radio_enabled_.store(*radio);
            }
            failed = !polled || !radio;
        }

        if (polled) {
            const ConnectionStatus& fresh_status = *polled;

            apply_polled_status(fresh_status);

            spdlog::trace(
                "[WifiBackend] NM: Status cache updated (connected={}, ssid='{}', signal={}%)",
                fresh_status.connected, fresh_status.ssid, fresh_status.signal_strength);
        } else if (running_) {
            spdlog::debug(
                "[WifiBackend] NM: Status poll failed/indeterminate — keeping last-known state");
        }

        // What nmcli's percent is above the dBm, taken from the first sample
        // after this read: the signal then moves on nmcli's scale, whatever
        // formula this NetworkManager uses.
        std::optional<int> signal_offset;
        probe->dbm = 0;
        sample_signal();

        // Sleep until a read is due.
        // Uses dedicated status_cv_mutex_ (not status_mutex_) so get_status() callers
        // aren't blocked during the wait. Safe because the predicates
        // (status_running_, status_refresh_requested_) are both atomic.
        bool awaiting_ipv4;
        {
            std::lock_guard<std::mutex> status_lock(status_mutex_);
            awaiting_ipv4 = cached_status_.awaiting_ipv4;
        }
        const Clock::time_point read_at = Clock::now();
        Clock::time_point signal_at = read_at;
        while (status_running_) {
            {
                std::unique_lock<std::mutex> lock(status_cv_mutex_);
                status_cv_.wait_for(lock, kLinkEventCheckInterval, [this] {
                    return !status_running_.load() || status_refresh_requested_.load();
                });
            }
            if (!status_running_) {
                break;
            }
            const Clock::time_point now = Clock::now();

            if (const int dbm = probe->dbm.exchange(0)) {
                std::lock_guard<std::mutex> status_lock(status_mutex_);
                // 0% is a link nmcli gave no signal for.
                if (cached_status_.connected && cached_status_.signal_strength > 0) {
                    if (!signal_offset) {
                        signal_offset = cached_status_.signal_strength - dbm;
                    }
                    cached_status_.signal_strength = std::clamp(dbm + *signal_offset, 1, 100);
                }
            }
            if (now - signal_at >= kSignalInterval) {
                signal_at = now;
                sample_signal();
            }

            // A kernel link or address event ends the wait at once: a link
            // leaving the activated state must clear the screens now.
            const bool link_event = link_events_ && link_events_->poll();
            const bool requested = status_refresh_requested_.load();
            if (link_event || requested) {
                last_wake = now;
            }
            const bool unsettled = failed || !link_events_ || now - last_wake < kSettleTime;
            if (status_read_due(
                    requested, link_event, awaiting_ipv4, unsettled,
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - read_at))) {
                break;
            }
        }
    }

    spdlog::debug("[WifiBackend] NM: Status polling thread exiting");
}

std::string WifiBackendNetworkManager::apply_polled_status(const ConnectionStatus& fresh_status) {
    // Update cache and fire events on connection state transitions.
    ConnectionStatus previous;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        previous = cached_status_;
        cached_status_ = fresh_status;
    }

    // prev_connected_ is maintained inside fire_event() (single source of
    // truth across the connect/disconnect/poll paths), so compare against
    // a plain load rather than exchanging here.
    bool now_connected = fresh_status.connected;
    bool was_connected = prev_connected_.load();

    if (now_connected && !was_connected) {
        if (connect_in_flight_.load()) {
            spdlog::debug("[WifiBackend] NM: Poll sees the join in progress; nmcli decides it");
            return {};
        }
        spdlog::info("[WifiBackend] NM: Connection detected via status poll");
        fire_event("CONNECTED", fresh_status.ssid.empty()
                                    ? std::string()
                                    : helix::wifi::wifi_connected_event_data(fresh_status.ssid));
        return "CONNECTED";
    }
    if (!now_connected && was_connected) {
        spdlog::info("[WifiBackend] NM: Disconnection detected via status poll");
        fire_event("DISCONNECTED");
        return "DISCONNECTED";
    }
    // No connection transition announces DHCP finishing, so say it here.
    if (now_connected && (fresh_status.ip_address != previous.ip_address ||
                          fresh_status.awaiting_ipv4 != previous.awaiting_ipv4)) {
        spdlog::debug("[WifiBackend] NM: Address changed (awaiting_ipv4={})",
                      fresh_status.awaiting_ipv4);
        fire_event("ADDRESS_CHANGED");
        return "ADDRESS_CHANGED";
    }
    return {};
}

void WifiBackendNetworkManager::request_status_refresh() {
    // Set flag so the thread re-polls immediately even if notification
    // arrives while poll_status_now() is running (not waiting on CV).
    status_refresh_requested_ = true;
    // Lock CV mutex to ensure notify isn't lost between predicate
    // check and wait_for entry in status_thread_func
    { std::lock_guard<std::mutex> lock(status_cv_mutex_); }
    status_cv_.notify_one();
}

// IPv4 Configuration

helix::net::Ipv4Result WifiBackendNetworkManager::get_ipv4_config(helix::net::Ipv4Config& out) {
    return helix::net::store_read(ipv4_store_.get(), wifi_interface_, helix::net::Ipv4Link::Wifi,
                                  out);
}

helix::net::Ipv4Result
WifiBackendNetworkManager::prepare_ipv4_change(const helix::net::Ipv4Config& next,
                                               helix::net::Ipv4Snapshot& out) {
    return helix::net::store_prepare(ipv4_store_.get(), wifi_interface_, helix::net::Ipv4Link::Wifi,
                                     next, out);
}

helix::net::Ipv4Result
WifiBackendNetworkManager::apply_ipv4_config(const helix::net::Ipv4Snapshot& target,
                                             const helix::net::Ipv4Config& config) {
    auto result = helix::net::store_apply(ipv4_store_.get(), target, config);
    request_status_refresh();
    return result;
}

#endif // !__APPLE__ && !__ANDROID__
