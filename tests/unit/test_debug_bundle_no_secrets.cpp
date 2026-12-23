// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_dir_guard.h"
#include "data_root_resolver.h"
#include "json_utils.h"
#include "system/debug_bundle_collector.h"
#include "wifi_saved_config.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ConfigDirGuard;
using json = nlohmann::json;

/**
 * Task 11's helix::wifi::store keeps every PSK the user has ever entered in
 * a HelixScreen-owned file, independent of wpa_supplicant's own config.
 * Debug bundles are user-uploaded and land in a shared triage flow, and
 * bundle log_tail already leaks SSIDs (prestonbrown/helixscreen#1191) — a
 * file of cleartext PSKs must not become a second, worse exit.
 *
 * collect_platform_files() uses an explicit allowlist (see
 * platform_diagnostic_files() in debug_bundle_collector.cpp) and
 * collect_sanitized_settings() reads only settings.json — neither names the
 * wifi store today, so this test is expected to PASS immediately. Its job is
 * to keep that true as a regression guard: something has to fail loudly the
 * day a future collector change starts sweeping arbitrary config-dir files
 * (or the store itself) into a bundle.
 */

namespace {

/// True if any key anywhere in the JSON tree (object keys at any depth,
/// including inside arrays) is exactly @p key_name. Recurses into both
/// objects and arrays so a collector that nests the store under some other
/// wrapper key still gets caught.
bool contains_key_anywhere(const json& node, const std::string& key_name) {
    if (node.is_object()) {
        for (const auto& [key, value] : node.items()) {
            if (key == key_name)
                return true;
            if (contains_key_anywhere(value, key_name))
                return true;
        }
    } else if (node.is_array()) {
        for (const auto& value : node) {
            if (contains_key_anywhere(value, key_name))
                return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("A saved WiFi PSK never reaches a debug bundle", "[debug-bundle][wifi][security]") {
    ConfigDirGuard guard("debug_bundle_no_secrets");

    // A unique, long, greppable literal — unambiguous as a substring match,
    // and distinctive enough that it could not plausibly appear in the
    // bundle for any reason other than the store leaking into it.
    const std::string distinctive_psk = "correct-horse-battery-staple-9f3e7ab21c";
    const std::string distinctive_ssid = "TotallyUniqueTestNetworkSSID-9f3e7ab21c";

    REQUIRE(helix::wifi::store::save({distinctive_ssid, distinctive_psk}));
    REQUIRE(helix::wifi::store::load().size() == 1);

    const json bundle = helix::DebugBundleCollector::collect();
    const std::string serialized = helix::json_util::safe_dump(bundle);

    // The PSK itself must never appear, anywhere, in any form.
    CHECK(serialized.find(distinctive_psk) == std::string::npos);

    // The SSID is PII too (the substance of #1191): a bundle that omits the
    // PSK but leaks the network name is still a leak.
    CHECK(serialized.find(distinctive_ssid) == std::string::npos);

    // No key named "wifi_networks" anywhere in the tree — that would be the
    // shape a naive "just dump the store file" collector change would take.
    CHECK_FALSE(contains_key_anywhere(bundle, "wifi_networks"));

    // Nor should the store's own filename appear — neither as a bundled
    // file's logical key nor embedded in some path/error string.
    const std::string store_basename =
        std::filesystem::path(helix::wifi::store::store_path()).filename().string();
    INFO("store basename: " << store_basename);
    CHECK(serialized.find(store_basename) == std::string::npos);
}

/**
 * The bundle captures Moonraker DB namespaces by explicit allowlist so a
 * filament-identity report arrives with the override records that decide what
 * the user actually sees. The same database holds Moonraker's user accounts and
 * API key, and `gcode_metadata` holds base64 thumbnails, so the allowlist is the
 * safety property: sanitize_value() is field-aware and cannot know what is
 * sensitive inside a namespace nobody has looked at.
 */
TEST_CASE("Bundled DB namespaces stay an allowlist of filament overrides",
          "[debug-bundle][security]") {
    const auto namespaces = helix::DebugBundleCollector::filament_override_namespaces();

    SECTION("it carries the three override stores and nothing else") {
        REQUIRE(namespaces.size() == 3);
        CHECK(std::find(namespaces.begin(), namespaces.end(), "lane_data") != namespaces.end());
        CHECK(std::find(namespaces.begin(), namespaces.end(), "helix-screen-afc-overrides") !=
              namespaces.end());
        CHECK(std::find(namespaces.begin(), namespaces.end(), "helix-screen-hh-overrides") !=
              namespaces.end());
    }

    SECTION("no credential-bearing or bulk namespace is ever listed") {
        // A future addition that reaches for one of these trips here rather
        // than shipping it to whoever the reporter forwards the bundle to.
        static const char* forbidden[] = {"authorization", "authorized_users", "users",  "secrets",
                                          "moonraker",     "gcode_metadata",   "history"};
        for (const auto& ns : namespaces) {
            for (const char* bad : forbidden) {
                INFO("namespace: " << ns << " vs forbidden: " << bad);
                CHECK(ns.find(bad) == std::string::npos);
            }
        }
    }
}

/**
 * The host census reports which processes contend for the display. A process's
 * arguments carry paths, device serials and addresses, so only argv[0]'s name
 * leaves, and every census string goes through sanitize_value().
 */
TEST_CASE("The host census ships process names, never their arguments",
          "[debug-bundle][security][1692]") {
    helix::diag::HostCensus census;
    census.os_pretty_name = "Vendor Linux built by builder@example.com";
    census.failed_units = std::vector<std::string>{"lightdm.service"};

    const std::string serial = "SN-9f3e7ab21c";
    const auto root = std::filesystem::temp_directory_path() / "helix_census_no_secrets";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "proc" / "42");
    {
        std::ofstream cmd(root / "proc" / "42" / "cmdline", std::ios::binary);
        cmd << "/usr/bin/guppyscreen" << '\0' << "--camera" << '\0' << "/dev/v4l/by-id/usb-Cam_"
            << serial << '\0';
    }
    census.processes = helix::diag::census_processes((root / "proc").string(), 32);
    std::filesystem::remove_all(root);
    REQUIRE(census.processes.size() == 1);

    const json sys = helix::DebugBundleCollector::collect_system_info({}, census);
    const std::string serialized = sys.dump();

    CHECK(serialized.find(serial) == std::string::npos);
    CHECK(serialized.find("--camera") == std::string::npos);
    CHECK(serialized.find("builder@example.com") == std::string::npos);
    CHECK(sys.at("display_processes").at(0).at("name") == json("guppyscreen"));
    CHECK(sys.at("failed_units") == json::array({"lightdm.service"}));

    SECTION("a box where systemd gave no answer reports no failed-unit list at all") {
        census.failed_units.reset();
        CHECK_FALSE(
            helix::DebugBundleCollector::collect_system_info({}, census).contains("failed_units"));
    }
}

/**
 * settings.json holds the lock PIN's hash record, the remote screen's pairing
 * secret and browser tokens, the Wi-Fi network and password, and the API keys.
 * A bundle carries settings for triage, so each of these must leave redacted,
 * by its key or by the shape of its value, while plain settings still read.
 */
TEST_CASE("Settings secrets never reach a debug bundle", "[debug-bundle][security]") {
    ConfigDirGuard guard("debug_bundle_settings_secrets");

    const std::string legacy_pin_hash =
        "8d969eef6ecad3c29a3a629280e686cf0c3f5d5a86aff3ca12020c923adc6c92";
    const std::string kdf_salt = "3f9a1c0e7b2d4f6a8c1e3b5d7f9a0c2e";
    const std::string kdf_key = "b7e4c1a9d3f60258e1c7a4b9d2f05836e9c1a7b4d0f2e5836c9a1b7d4e0f2a58";
    const std::string kdf_record = "pbkdf2-sha512$210000$" + kdf_salt + "$" + kdf_key;
    const std::string pair_secret = "PairCode-517283";
    const std::string paired_token = "browser-token-7Qx2Lm9Vz4";
    const std::string wifi_ssid = "HomeNetwork-Ssid-61c2";
    const std::string wifi_password = "WifiPass-61c2-hunter";
    const std::string wifi_psk = "PskValue-61c2-lima";
    const std::string wifi_passphrase = "Passphrase-61c2-oscar";
    const std::string moonraker_key = "MoonKey61c2abc";
    const std::string spoolman_key = "SpoolKey61c2xyz";
    // The names FlashForge's Adventurer5M.json, a bundled platform file, keeps them under.
    const std::string web_password = "ff61c2web";
    const std::string lan_code = "4c61c2a3";
    const std::string cloud_login = "owner-61c2";

    json settings = {
        {"config_version", 1},
        {"display_name", "Bench Voron"},
        {"security",
         {{"pin_hash", kdf_record},
          {"pin_hash_legacy", legacy_pin_hash},
          {"pin_misses", 4},
          {"pin_misses_remote", 2},
          {"auto_lock", true}}},
        {"remote_screen",
         {{"enabled", true},
          {"port", 8086},
          {"pair_secret", pair_secret},
          {"paired_tokens", json::array({paired_token})}}},
        {"wifi",
         {{"ssid", wifi_ssid},
          {"password", wifi_password},
          {"psk", wifi_psk},
          {"passphrase", wifi_passphrase}}},
        {"wifi_country", "US"},
        {"printers", {{"default", {{"moonraker_api_key", moonraker_key}}}}},
        {"spoolman", {{"api_key", spoolman_key}}},
        {"webConsole", {{"userID", "admin"}, {"userPass", web_password}}},
        {"general", {{"lanCode", lan_code}, {"bypass", true}}},
        {"flashcloud", {{"flashCloudAccount", cloud_login}}},
        {"AppUserInfo", {{"UserName", cloud_login}}},
    };
    {
        std::ofstream out(guard.dir / "settings.json");
        out << settings.dump();
    }

    const json collected = helix::DebugBundleCollector::collect_sanitized_settings();
    // The guard's settings.json is the one read, or nothing below proves anything.
    REQUIRE(collected.value("display_name", "") == "Bench Voron");

    const std::string serialized = helix::json_util::safe_dump(collected);
    for (const std::string& secret :
         {legacy_pin_hash, kdf_record, kdf_salt, kdf_key, pair_secret, paired_token, wifi_ssid,
          wifi_password, wifi_psk, wifi_passphrase, moonraker_key, spoolman_key, web_password,
          lan_code, cloud_login}) {
        INFO("secret: " << secret);
        CHECK(serialized.find(secret) == std::string::npos);
    }
    // A miss count tells an attacker how many guesses remain before a wait.
    CHECK(collected["security"]["pin_misses"] == json("[REDACTED]"));
    CHECK(collected["security"]["pin_misses_remote"] == json("[REDACTED]"));

    // Plain settings stay readable for triage.
    CHECK(collected["security"]["auto_lock"] == json(true));
    CHECK(collected["remote_screen"]["port"] == json(8086));
    CHECK(collected["wifi_country"] == json("US"));
    CHECK(collected["general"]["bypass"] == json(true));
}

TEST_CASE("A KDF or crypt record is redacted wherever it appears", "[debug-bundle][security]") {
    using helix::DebugBundleCollector;
    const std::string salt = "0011223344556677889900aabbccddee";
    const std::string record = "pbkdf2-sha512$210000$" + salt + "$ffeeddccbbaa99887766554433221100";

    // Under a key no pattern names.
    json node = {{"notes", record},
                 {"history", json::array({"$6$rounds=5000$saltsalt$abcdefXYZ"})}};
    const std::string out = DebugBundleCollector::sanitize_json(node).dump();
    CHECK(out.find(salt) == std::string::npos);
    CHECK(out.find("saltsalt") == std::string::npos);

    // Inside a line of text, with the words around it kept.
    const std::string line =
        DebugBundleCollector::sanitize_value("stored record " + record + " for user");
    CHECK(line.find(salt) == std::string::npos);
    CHECK(line.find("stored record") != std::string::npos);
    CHECK(DebugBundleCollector::sanitize_value(
              "$argon2id$v=19$m=65536,t=3,p=4$c29tZXNhbHQ$RdescudvJCsgt3ub")
              .find("c29tZXNhbHQ") == std::string::npos);
    CHECK(DebugBundleCollector::sanitize_value("$2b$12$R9h/cIPz0gi.URNNX3kh2OPST9/PgBkqquzi") ==
          "[REDACTED_HASH]");
}

TEST_CASE("A log line carrying a PIN hash or a token list is redacted",
          "[debug-bundle][security]") {
    using helix::DebugBundleCollector;
    const std::string hash(64, 'a');
    const std::string pin_line =
        DebugBundleCollector::sanitize_value("lock: loaded pin_hash=" + hash + " from settings");
    CHECK(pin_line.find(hash) == std::string::npos);
    CHECK(pin_line.find("pin_hash") != std::string::npos);

    const std::string tokens_line = DebugBundleCollector::sanitize_value(
        "web: paired_tokens=[tokA1b2c3d4e5f6, tokG7h8i9j0k1l2] loaded");
    CHECK(tokens_line.find("tokA1b2c3d4e5f6") == std::string::npos);
    CHECK(tokens_line.find("tokG7h8i9j0k1l2") == std::string::npos);
    CHECK(tokens_line.find("paired_tokens") != std::string::npos);

    // FlashForge's own names, and a Philips Hue login in Moonraker's config dump.
    CHECK(DebugBundleCollector::sanitize_value(
              "{'lanCode': '4c61c2a3', 'userPass': 'ff61c2web', 'flashCloudAccount': 'o-61c2'}") ==
          "{'lanCode': [REDACTED], 'userPass': [REDACTED], 'flashCloudAccount': [REDACTED]}");
    CHECK(DebugBundleCollector::sanitize_value("user = hUe61c2abcdefghijklmnopqrstuvwxyz0123") ==
          "user = [REDACTED]");
    CHECK(DebugBundleCollector::sanitize_value("username = printer") == "username = printer");
}

TEST_CASE("Printer pins, hashes and network fields stay diagnostic", "[debug-bundle][privacy]") {
    // Klipper names its MCU pins `*_pin` and `pin`, BLTouch options start with
    // `pin_`, and Moonraker's update manager reports git hashes: none is a
    // secret, and a triage reader needs each of them.
    json cfg = R"({
        "stepper_x": {"step_pin": "PF13", "endstop_pin": "^PG6"},
        "output_pin caselight": {"pin": "PB3"},
        "bltouch": {"sensor_pin": "^PB7", "pin_up_touch_mode_reports_triggered": false,
                    "pin_move_time": 0.68},
        "update_manager": {"current_hash": "0123456789abcdef0123456789abcdef01234567",
                           "remote_hash": "fedcba9876543210fedcba9876543210fedcba98"},
        "gcode_macro PRINT_START": {"gcode": "SET_PIN PIN=caselight VALUE=1"},
        "network": {"rssi": -52, "wifi_country": "US"}
    })"_json;

    const json out = helix::DebugBundleCollector::sanitize_json(cfg);
    CHECK(out["stepper_x"]["step_pin"] == json("PF13"));
    CHECK(out["stepper_x"]["endstop_pin"] == json("^PG6"));
    CHECK(out["output_pin caselight"]["pin"] == json("PB3"));
    CHECK(out["bltouch"]["sensor_pin"] == json("^PB7"));
    CHECK(out["bltouch"]["pin_up_touch_mode_reports_triggered"] == json(false));
    CHECK(out["bltouch"]["pin_move_time"] == json(0.68));
    CHECK(out["update_manager"]["current_hash"] == cfg["update_manager"]["current_hash"]);
    CHECK(out["update_manager"]["remote_hash"] == cfg["update_manager"]["remote_hash"]);
    CHECK(out["gcode_macro PRINT_START"]["gcode"] == json("SET_PIN PIN=caselight VALUE=1"));
    CHECK(out["network"] == cfg["network"]);
}
