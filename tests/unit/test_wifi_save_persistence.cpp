// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if !defined(__APPLE__) && !defined(__ANDROID__)

#include "../../include/wifi_backend_wpa_supplicant.h"

#include <string>

#include "../catch_amalgamated.hpp"

/**
 * WiFi credential persistence verification.
 *
 * Device-verified on a Snapmaker U1 (2026-07-29): wpa_supplicant answers
 * SAVE_CONFIG with "OK" and never writes the config file. Reply "OK", config
 * mtime unchanged, zero `network={` blocks afterwards, and the path provably
 * writable (a direct append succeeded). The credentials lived in the daemon's
 * memory only, so every power-off silently lost the user's WiFi — matching the
 * field report "WiFi disconnects every time I turn off the printer".
 *
 * `save_result == "OK\n"` is not proof the credentials were saved. These tests pin
 * the rule: the config file's contents are the only authority on whether
 * credentials will survive a reboot.
 */

/**
 * WiFi credential persistence verification.
 *
 * Device-verified on a Snapmaker U1 (2026-07-29): wpa_supplicant answers
 * SAVE_CONFIG with "OK" and never writes the config file. Reply "OK", config
 * mtime unchanged, zero `network={` blocks afterwards, and the path provably
 * writable (a direct append succeeded). The credentials lived in the daemon's
 * memory only, so every power-off silently lost the user's WiFi — matching the
 * field report "WiFi disconnects every time I turn off the printer".
 *
 * `save_result == "OK\n"` is not proof the credentials were saved. These tests pin
 * the rule: the config file's contents are the only authority on whether
 * credentials will survive a reboot.
 */

using helix::wifi::detail::classify_removal_result;
using helix::wifi::detail::classify_save_result;
using helix::wifi::detail::classify_scan_reply;
using helix::wifi::detail::RemovalPersistence;
using helix::wifi::detail::wpa_config_has_network;

using helix::wifi::detail::SavePersistence;
using helix::wifi::detail::ScanTrigger;

using helix::wifi::detail::wpa_string_is_valid;

namespace {

// A wpa_supplicant config the way the U1 leaves it: headers, no networks.
constexpr const char* kEmptyConfig = "ctrl_interface=/var/run/wpa_supplicant\n"
                                     "ap_scan=1\n"
                                     "update_config=1\n";

constexpr const char* kConfigWithNetwork = "ctrl_interface=/var/run/wpa_supplicant\n"
                                           "ap_scan=1\n"
                                           "update_config=1\n"
                                           "\n"
                                           "network={\n"
                                           "\tssid=\"HomeNet\"\n"
                                           "\tpsk=\"secretpass\"\n"
                                           "}\n";

} // namespace

// Reply "OK" with an unwritten config is what a Snapmaker U1 does: only the file counts.
TEST_CASE("SAVE_CONFIG counts only when the SSID is on disk", "[network][wpa][persistence]") {
    struct Row {
        const char* reply;
        const char* config;
        const char* ssid;
        SavePersistence expected;
    };
    const Row rows[] = {
        {"OK\n", kEmptyConfig, "HomeNet", SavePersistence::NotPersisted},
        {"OK\n", kConfigWithNetwork, "HomeNet", SavePersistence::Persisted},
        {"OK", kConfigWithNetwork, "HomeNet", SavePersistence::Persisted},
        {"FAIL\n", kConfigWithNetwork, "HomeNet", SavePersistence::NotPersisted},
        {"", kConfigWithNetwork, "HomeNet", SavePersistence::NotPersisted},
        {"OK\n", kConfigWithNetwork, "SomeOtherNet", SavePersistence::NotPersisted},
    };
    for (const auto& row : rows) {
        CAPTURE(row.reply, row.config, row.ssid);
        CHECK(classify_save_result(row.reply, row.config, row.ssid) == row.expected);
    }
}

// The injection barrier before SET_NETWORK <id> ssid "<value>".
TEST_CASE("wpa_string_is_valid rejects command-injection characters",
          "[network][wpa][validation]") {
    struct Row {
        std::string value;
        bool valid;
    };
    const Row rows[] = {
        {"HomeNetwork", true},
        {"My Home Net", true},
        {std::string(255, 'x'), true},
        {std::string(256, 'x'), false},
        {"", false},
        {"Evil\" psk \"x", false},
        {"back\\slash", false},
        {"line\nbreak", false},
        {"line\rbreak", false},
        {"a\tb", false},
        {std::string("a\x01") + "b", false},
        {std::string("a\x7f") + "b", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.value);
        CHECK(wpa_string_is_valid(row.value) == row.valid);
    }
}

// FAIL-BUSY means a scan is already running and its SCAN_COMPLETE still arrives.
TEST_CASE("classify_scan_reply treats FAIL-BUSY as a scan in flight, not a failure",
          "[wifi][unit][ad5x]") {
    struct Row {
        const char* reply;
        ScanTrigger expected;
    };
    const Row rows[] = {
        {"OK\n", ScanTrigger::Started},
        {"FAIL-BUSY\n", ScanTrigger::AlreadyBusy},
        {"FAIL-BUSYNESS\n", ScanTrigger::AlreadyBusy},
        {"FAIL\n", ScanTrigger::Failed},
        {"FAIL-B\n", ScanTrigger::Failed},
        {"UNKNOWN COMMAND\n", ScanTrigger::Failed},
        {"", ScanTrigger::NoReply},
    };
    for (const auto& row : rows) {
        CAPTURE(row.reply);
        CHECK(classify_scan_reply(row.reply) == row.expected);
    }
}

TEST_CASE("wpa_config_has_network matches whole SSID tokens", "[network][wpa][persistence]") {
    const char* decoy = "network={\n\tscan_ssid=\"Decoy\"\n\tssid=\"Real\"\n}\n";
    const char* two = "network={\n\tssid=\"First\"\n}\nnetwork={\n\tssid=\"Second\"\n}\n";
    const char* spaces = "network={\n\tssid=\"My Home Net\"\n}\n";
    struct Row {
        const char* config;
        const char* ssid;
        bool found;
    };
    const Row rows[] = {
        {kConfigWithNetwork, "HomeNet", true},
        {kConfigWithNetwork, "Home", false},
        {kConfigWithNetwork, "HomeNetExtra", false},
        {kConfigWithNetwork, "", false},
        {kEmptyConfig, "", false},
        {"", "HomeNet", false},
        {decoy, "Decoy", false},
        {decoy, "Real", true},
        {two, "First", true},
        {two, "Second", true},
        {two, "Third", false},
        {spaces, "My Home Net", true},
    };
    for (const auto& row : rows) {
        CAPTURE(row.config, row.ssid);
        CHECK(wpa_config_has_network(row.config, row.ssid) == row.found);
    }
}

// An AD5X's vendor config cannot be read back, and "SSID not in an empty string" is not a
// removal: absence counts only when the file was actually read.
TEST_CASE("classify_removal_result separates verified absence from an unread config",
          "[wifi][unit][persistence]") {
    struct Row {
        const char* name;
        bool has_path;
        bool readable;
        const char* config;
        const char* ssid;
        RemovalPersistence expected;
    };
    const Row rows[] = {
        {"read, SSID gone", true, true, kEmptyConfig, "HomeNet", RemovalPersistence::Verified},
        {"read, SSID still there", true, true, kConfigWithNetwork, "HomeNet",
         RemovalPersistence::StillListed},
        {"unreadable", true, false, "", "HomeNet", RemovalPersistence::Unverifiable},
        {"unreadable, SSID never there", true, false, "", "NeverConfigured",
         RemovalPersistence::Unverifiable},
        {"no -c path", false, false, "", "HomeNet", RemovalPersistence::Unverifiable},
        {"truncated to nothing but read", true, true, "", "HomeNet", RemovalPersistence::Verified},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(classify_removal_result(row.has_path, row.readable, row.config, row.ssid) ==
              row.expected);
    }
}

#endif // !__APPLE__ && !__ANDROID__
