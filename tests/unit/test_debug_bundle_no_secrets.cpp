// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_debug_bundle_modal.h"
#include "ui_nav_manager.h"

#include "../counting_worker_stub.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/update_queue.h"
#include "json_utils.h"
#include "netd_test_server.h"
#include "printer_event_journal.h"
#include "system/bundle_timeline.h"
#include "system/debug_bundle_collector.h"
#include "wifi_saved_config.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utime.h>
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

    // A unique, long, greppable literal, unambiguous as a substring match,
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

    // No key named "wifi_networks" anywhere in the tree, that would be the
    // shape a naive "just dump the store file" collector change would take.
    CHECK_FALSE(contains_key_anywhere(bundle, "wifi_networks"));

    // Nor should the store's own filename appear, neither as a bundled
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

    SECTION("it carries the four override stores and nothing else") {
        REQUIRE(namespaces.size() == 4);
        CHECK(std::find(namespaces.begin(), namespaces.end(), "lane_data") != namespaces.end());
        CHECK(std::find(namespaces.begin(), namespaces.end(), "helix-screen-afc-overrides") !=
              namespaces.end());
        CHECK(std::find(namespaces.begin(), namespaces.end(), "helix-screen-hh-overrides") !=
              namespaces.end());
        CHECK(std::find(namespaces.begin(), namespaces.end(), "helix-screen-ifs-overrides") !=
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

namespace {

/// A printer's log directory on this host, handed to collect() through its
/// LogLocator. Each file's mtime is set explicitly, so the bundle's age and
/// staleness verdicts read from literals.
class LocalLogDir {
  public:
    LocalLogDir() : root_(helix::test::unique_temp_dir("helix_bundle_logs")) {
        std::filesystem::create_directories(root_);
    }
    ~LocalLogDir() {
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    std::string write(const std::string& name, const std::string& body, std::time_t mtime) {
        const std::string path = root_ + "/" + name;
        std::ofstream(path) << body;
        const utimbuf times{mtime, mtime};
        REQUIRE(::utime(path.c_str(), &times) == 0);
        paths_[name] = path;
        return path;
    }

    helix::LogLocator locator() const {
        return [paths = paths_](const std::string& name) -> std::vector<std::string> {
            auto it = paths.find(name);
            if (it == paths.end())
                return {};
            return {it->second};
        };
    }

  private:
    std::string root_;
    std::map<std::string, std::string> paths_;
};

/// A klippy.log tail as Klipper writes it: the start banner, a config dump
/// (which the bundle elides whole), then the runtime lines a user's macros and
/// shell commands put secrets into, among the ordinary lines a triager reads.
const char* const kKlippyLog =
    "Start printer at Mon Nov 16 10:00:00 2026 (1763287200.0 12.3)\n"
    "===== Config file =====\n"
    "[gcode_shell_command snapshot]\n"
    "command = curl -s http://192.168.1.40:8080/?action=snapshot\n"
    "=======================\n"
    "Running command {curl -s http://octo:hunter2pass@192.168.1.40:8080/?action=snapshot}\n"
    "Read 1781.2: 'NOTIFY URL=https://discord.com/api/webhooks/112233/AbCdEfGhIjKlMnOp\\n'\n"
    "ghp_aB3dE5fG7hI9jK1lM3nO5pQ7rS9tU1vW3xY5\n"
    "Echo: print started by owner.name@example.com\n"
    "webhooks client 4321: Client info {'program': 'Mainsail', 'access_token': "
    "'eyJhbGciOiJIUzI1'}\n"
    "webhooks client 1234: New connection from 8.8.4.4\n"
    "webhooks client 5678: New connection from 192.168.1.50\n"
    "Host network: wlan0 ether dc:a6:32:12:34:56\n"
    "MCU error during connect\n"
    "Stats 1234.5: gcodein=0 mcu: mcu_awake=0.003 mcu_task_avg=0.000010\n";

} // namespace

/**
 * klippy.log read off this host's disk goes through the same line scrubber as
 * every other log in the bundle. The config dump inside it is where a user's
 * webhook URLs, shell-command credentials and pasted tokens end up.
 */
TEST_CASE("A local klippy.log reaches the bundle scrubbed and otherwise intact",
          "[debug-bundle][security]") {
    LocalLogDir dir;
    const std::time_t now = std::time(nullptr);
    const std::string klippy = dir.write("klippy.log", kKlippyLog, now);

    helix::BundleOptions opts;
    opts.include_klipper_logs = true;
    opts.log_locator = dir.locator();
    const json bundle = helix::DebugBundleCollector::collect(opts);

    REQUIRE(bundle.contains("klipper_log"));
    const std::string log = bundle["klipper_log"].get<std::string>();
    INFO(log);
    // Read from the fixture, not from Moonraker or this machine's own Klipper.
    REQUIRE(log.rfind("[read from local disk: " + klippy + ", last written ", 0) == 0);

    SECTION("secrets are redacted") {
        CHECK(log.find("discord.com/api/webhooks") == std::string::npos);
        CHECK(log.find("AbCdEfGhIjKlMnOp") == std::string::npos);
        CHECK(log.find("[REDACTED_WEBHOOK]") != std::string::npos);

        CHECK(log.find("hunter2pass") == std::string::npos);
        CHECK(log.find("http://[REDACTED_CREDENTIALS]@192.168.1.40:8080/?action=snapshot") !=
              std::string::npos);

        CHECK(log.find("ghp_aB3dE5fG7hI9jK1lM3nO5pQ7rS9tU1vW3xY5") == std::string::npos);
        CHECK(log.find("\n[REDACTED_TOKEN]\n") != std::string::npos);

        CHECK(log.find("owner.name@example.com") == std::string::npos);
        CHECK(log.find("Echo: print started by [REDACTED_EMAIL]") != std::string::npos);

        CHECK(log.find("dc:a6:32:12:34:56") == std::string::npos);
        CHECK(log.find("wlan0 ether [REDACTED_MAC]") != std::string::npos);

        CHECK(log.find("eyJhbGciOiJIUzI1") == std::string::npos);
        CHECK(log.find("'program': 'Mainsail', 'access_token': [REDACTED]") != std::string::npos);

        CHECK(log.find("8.8.4.4") == std::string::npos);
        CHECK(log.find("webhooks client 1234: New connection from ip#") != std::string::npos);
    }

    SECTION("diagnostic lines survive") {
        CHECK(log.find("Start printer at Mon Nov 16 10:00:00 2026") != std::string::npos);
        CHECK(log.find("New connection from 192.168.1.50") != std::string::npos);
        CHECK(log.find("MCU error during connect") != std::string::npos);
        CHECK(log.find("Stats 1234.5: gcodein=0 mcu: mcu_awake=0.003") != std::string::npos);
    }
}

/**
 * The Klipper log metadata compares the klippy.log's last write with Klippy's
 * latest connection in moonraker.log, both read through the same locator. A
 * copy written before that connection is some earlier session's and says so.
 */
TEST_CASE("klipper_log_meta judges a local klippy.log against moonraker.log",
          "[debug-bundle][klippy]") {
    helix::LocalEventJournal::instance().clear();
    LocalLogDir dir;
    // 2020-01-01T00:00:00Z.
    const std::time_t old_write = 1577836800;
    const std::string moonraker_log =
        "2026-11-16 10:05:00,123 [klippy_connection.py:_on_connection_established()] - "
        "Klippy Connection Established\n";

    helix::BundleOptions opts;
    opts.include_klipper_logs = true;
    opts.include_moonraker_logs = true;

    SECTION("a klippy.log older than the connection is stale and bannered") {
        const std::string klippy = dir.write("klippy.log", kKlippyLog, old_write);
        dir.write("moonraker.log", moonraker_log, std::time(nullptr));
        opts.log_locator = dir.locator();
        const json bundle = helix::DebugBundleCollector::collect(opts);

        REQUIRE(bundle.contains("klipper_log_meta"));
        const json& meta = bundle["klipper_log_meta"];
        INFO(meta.dump());
        CHECK(meta["source"] == "local");
        CHECK(meta["path"] == klippy);
        CHECK(meta["modified"] == "2020-01-01T00:00:00Z");
        CHECK(meta["last_stamp"] == "2026-11-16 10:00:00");
        CHECK(meta["klippy_connected_from"] == "moonraker.log");
        CHECK(meta["stale"] == true);
        CHECK(bundle["klipper_log"].get<std::string>().rfind(
                  "[helix] STALE: this klippy.log was last written 2020-01-01T00:00:00Z", 0) == 0);
    }

    SECTION("a klippy.log written since the connection is current") {
        dir.write("klippy.log", kKlippyLog, std::time(nullptr));
        dir.write("moonraker.log", moonraker_log, std::time(nullptr));
        opts.log_locator = dir.locator();
        const json bundle = helix::DebugBundleCollector::collect(opts);

        REQUIRE(bundle.contains("klipper_log_meta"));
        CHECK(bundle["klipper_log_meta"]["klippy_connected_from"] == "moonraker.log");
        CHECK(bundle["klipper_log_meta"]["stale"] == false);
        CHECK(bundle["klipper_log"].get<std::string>().rfind("[read from local disk: ", 0) == 0);
    }
}

/**
 * moonraker.log opens with Moonraker's whole configuration, written back as
 * `key = value`, and logs every request URI. Both carry credentials: an MQTT
 * or smart-plug password and token, a webcam's basic-auth URL, a one-shot
 * websocket token, an API key header. The key names stay so the config reads.
 */
TEST_CASE("A local moonraker.log reaches the bundle with its credentials redacted",
          "[debug-bundle][security]") {
    LocalLogDir dir;
    dir.write("moonraker.log",
              "2026-11-16 10:00:00,001 [server.py:main()] - Starting Moonraker on (0.0.0.0, 7125)\n"
              "#################### Moonraker Configuration ####################\n"
              "[authorization]\n"
              "force_logins = False\n"
              "enable_api_key = True\n"
              "trusted_clients = 192.168.1.0/24\n"
              "[mqtt]\n"
              "address = 192.168.1.20\n"
              "username = printer\n"
              "password = Hunter2-mqtt\n"
              "[power plug]\n"
              "type = homeassistant\n"
              "token: eyJ0eXAiOiJKV1QiLCJhbGciOi\n"
              "[power lamp]\n"
              "type = hue\n"
              "user = hUe61c2abcdefghijklmnopqrstuvwxyz01234567\n"
              "{'lanCode': '4c61c2a3', 'userPass': 'ff61c2web', 'flashCloudAccount': 'o-61c2'}\n"
              "[webcam cam1]\n"
              "stream_url = http://cam:CamPass9@192.168.1.41/stream\n"
              "[notifier print_done]\n"
              "url = tgram://123456789:AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw/987654321\n"
              "Cached: A://.cache/helix_thumbs/1.bin\n"
              "url = x://ckey9f2/csecret9f2/akey9f2/asecret9f2\n"
              "events = complete\n"
              "[notifier failed]\n"
              "url = discord://4174216298/JHMHI8qBe7bk2ZwO5U711o3dV_js\n"
              "[notifier mail]\n"
              "url = mailto://ownername:MailPass7@gmail.com?to=owner@example.com\n"
              "[notifier phone]\n"
              "url = pover://uQiRzpo4DXghDmr9QzzfQu27cmVRsG@azGDORePK8gMaC0QOYAMyEEuzJnyUi\n"
              "klippy_ws = ws://192.168.1.50:7125/websocket\n"
              "#################################################################\n"
              "2026-11-16 10:00:05,120 [app.py:log_request()] - 101 GET "
              "/websocket?token=Q8F2K1ZP7XWM&client=mainsail (192.168.1.50) 2.31ms\n"
              "2026-11-16 10:00:06,200 [app.py:log_request()] - X-Api-Key: 6b1d3c9fa0e24e57 "
              "Authorization: Bearer eyJhbGciOiJSUzI1Nb\n"
              "2026-11-16 10:00:07,300 [klippy_connection.py:_on_connection_established()] - "
              "Klippy Connection Established\n",
              std::time(nullptr));

    helix::BundleOptions opts;
    opts.include_moonraker_logs = true;
    opts.log_locator = dir.locator();
    const json bundle = helix::DebugBundleCollector::collect(opts);

    REQUIRE(bundle.contains("moonraker_log"));
    // Klipper logs were not asked for, so none ship.
    CHECK_FALSE(bundle.contains("klipper_log"));
    const std::string log = bundle["moonraker_log"].get<std::string>();
    INFO(log);
    for (const char* secret :
         {"hUe61c2abc", "4c61c2a3", "ff61c2web", "o-61c2", "Hunter2-mqtt",
          "eyJ0eXAiOiJKV1QiLCJhbGciOi", "CamPass9", "Q8F2K1ZP7XWM", "6b1d3c9fa0e24e57",
          "eyJhbGciOiJSUzI1Nb", "AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw",
          "JHMHI8qBe7bk2ZwO5U711o3dV_js", "MailPass7", "ownername",
          "uQiRzpo4DXghDmr9QzzfQu27cmVRsG", "azGDORePK8gMaC0QOYAMyEEuzJnyUi"}) {
        INFO("secret: " << secret);
        CHECK(log.find(secret) == std::string::npos);
    }
    CHECK(log.find("\npassword = [REDACTED]\n") != std::string::npos);
    // A notifier URL keeps its scheme, so the line still names the service.
    CHECK(log.find("\nurl = tgram://[REDACTED]\n") != std::string::npos);
    CHECK(log.find("A://.cache/helix_thumbs/1.bin") != std::string::npos);
    CHECK(log.find("\nurl = x://[REDACTED]\n") != std::string::npos);
    CHECK(log.find("\nurl = discord://[REDACTED]\n") != std::string::npos);
    CHECK(log.find("\nurl = mailto://[REDACTED]\n") != std::string::npos);
    CHECK(log.find("\nurl = pover://[REDACTED]\n") != std::string::npos);
    // Web and websocket URLs are diagnostic and keep their host and path.
    CHECK(log.find("\nklippy_ws = ws://192.168.1.50:7125/websocket\n") != std::string::npos);
    CHECK(log.find("http://[REDACTED_CREDENTIALS]@192.168.1.41/stream") != std::string::npos);
    CHECK(log.find("\ntoken: [REDACTED]\n") != std::string::npos);
    CHECK(log.find("/websocket?token=[REDACTED]&client=mainsail (192.168.1.50)") !=
          std::string::npos);
    CHECK(log.find("X-Api-Key: [REDACTED]\n") != std::string::npos);
    // Settings that only name a credential are diagnostic and stay.
    CHECK(log.find("\nenable_api_key = True\n") != std::string::npos);
    CHECK(log.find("\nforce_logins = False\n") != std::string::npos);
    CHECK(log.find("\nusername = printer\n") != std::string::npos);
    CHECK(log.find("\n[authorization]\n") != std::string::npos);
    CHECK(log.find("Klippy Connection Established") != std::string::npos);
}

/**
 * settings.json holds the lock PIN's hash record, the remote screen's pairing
 * secret and browser tokens, the Wi-Fi network and password, and the API keys.
 * A bundle carries settings for triage, so each of these must leave redacted,
 * by its key or by the shape of its value, while plain settings still read.
 */
TEST_CASE("A crypt record is redacted under a key no pattern names", "[debug-bundle][security]") {
    const std::string out = helix::DebugBundleCollector::sanitize_value(
        "stored pbkdf2-sha512$210000$0011223344556677$ffeeddccbbaa99887766 for user");
    CHECK(out.find("0011223344556677") == std::string::npos);
    CHECK(out.find("stored") != std::string::npos);
}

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

// The debug-bundle modal's status line follows the upload: it says it is
//        collecting until the POST starts, then that it is uploading, then the
//        modal shows the share code (prestonbrown/helixscreen#2374).
//
// The collector and the worker are stubs: the collect override blocks until the
// test lets it go, and HELIX_BUNDLE_WORKER_URL points at a loopback stub, so
// nothing leaves the process.

namespace {

struct SubjectLog {
    std::vector<std::string> entries;
};

void on_state(lv_observer_t* o, lv_subject_t* s) {
    auto* log = static_cast<SubjectLog*>(lv_observer_get_user_data(o));
    log->entries.push_back("state=" + std::to_string(lv_subject_get_int(s)));
}

void on_status(lv_observer_t* o, lv_subject_t* s) {
    auto* log = static_cast<SubjectLog*>(lv_observer_get_user_data(o));
    log->entries.push_back(std::string("status=") + lv_subject_get_string(s));
}

class DebugBundleModalFixture : public LVGLUITestFixture {
  protected:
    DebugBundleModalFixture() {
        base_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(helix::PanelId::Home)] = base_;
        NavigationManager::instance().set_panels(panels);

        url_.set(stub_.url());
        opt_in_.set("1");
        helix::DebugBundleCollector::set_collect_override_for_test(
            [this](const helix::BundleOptions&) {
                while (!release_collect_) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                return nlohmann::json{{"diag_upload_marked", false}};
            });
    }

    ~DebugBundleModalFixture() override {
        release_collect_ = true;
        helix::DebugBundleCollector::set_collect_override_for_test(nullptr);
        lv_obj_delete(base_);
    }

    lv_obj_t* base_ = nullptr;
    std::atomic<bool> release_collect_{false};
    helix_test::CountingWorkerStub stub_{"{\"share_code\":\"TESTCODE\"}"};
    helix_test::EnvVarGuard url_{"HELIX_BUNDLE_WORKER_URL"};
    helix_test::EnvVarGuard opt_in_{"HELIX_DIAGNOSTIC_UPLOADS"};
};

} // namespace

TEST_CASE_METHOD(DebugBundleModalFixture,
                 "debug bundle modal: collecting, then uploading, then done, in that order",
                 "[debug-bundle][ui]") {
    DebugBundleModal modal;
    REQUIRE(modal.show_modal(test_screen()));

    lv_subject_t* state = lv_xml_get_subject(nullptr, "debug_bundle_state");
    lv_subject_t* status = lv_xml_get_subject(nullptr, "debug_bundle_status");
    REQUIRE(state != nullptr);
    REQUIRE(status != nullptr);

    // An observer reports the current value when it is added; drop that one.
    SubjectLog log;
    lv_subject_add_observer(state, on_state, &log);
    lv_subject_add_observer(status, on_status, &log);
    log.entries.clear();

    lv_obj_t* upload = lv_obj_find_by_name(modal.dialog(), "btn_upload");
    REQUIRE(upload != nullptr);
    lv_obj_send_event(upload, LV_EVENT_CLICKED, nullptr);

    // Collection is held open: the line must still say so after the queue ran.
    for (int i = 0; i < 20; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler();
    }
    CHECK(std::string(lv_subject_get_string(status)) == lv_tr("Collecting data..."));
    CHECK(lv_subject_get_int(state) == 1);

    release_collect_ = true;
    REQUIRE(wait_until([&] { return lv_subject_get_int(state) == 2; }));

    const std::vector<std::string> expected = {
        "state=1",
        std::string("status=") + lv_tr("Collecting data..."),
        std::string("status=") + lv_tr("Uploading..."),
        "state=2",
    };
    CHECK(log.entries == expected);
    CHECK(stub_.request_count() == 1);
}

TEST_CASE("BundleTimeline: the summary names the three largest steps, largest first",
          "[debug-bundle]") {
    helix::BundleTimeline t;
    t.record("system", 40);
    t.record("klipper_log", 3210, 1490000);
    t.record("settings", 5);
    t.record("moonraker_log", 640, 470000);
    t.record("kernel_log", 90);

    CHECK(t.summary(4100) == "total 4100 ms; largest: klipper_log 3210 ms, moonraker_log 640 ms, "
                             "kernel_log 90 ms");
}
