// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_config_manager.h"

#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::MoonrakerConfigManager;

namespace {

/// Exact-match predicate: every section Moonraker reported is present.
///
/// classify_section_match() grades DEGREES of agreement, which is what production
/// needs; most assertions below only care about the clean case, and read better
/// spelled as one. A file may still carry sections Moonraker never reported (the
/// `[include ...]` line HelixScreen adds) — only absences count against it.
bool defines_all(const std::string& content, const std::vector<std::string>& required) {
    return MoonrakerConfigManager::classify_section_match(content, required).verdict ==
           helix::SectionMatch::Match;
}

} // namespace

// has_section

TEST_CASE("has_section matches a whole, uncommented section header", "[config_manager]") {
    struct Row {
        const char* content;
        const char* section;
        bool expected;
    };
    const Row rows[] = {
        {"[spoolman]\nserver: http://localhost:7912\n", "spoolman", true},
        {"[server]\nhost: localhost\n", "spoolman", false},
        {"", "spoolman", false},
        {"# [spoolman]\n# server: http://localhost:7912\n", "spoolman", false},
        {"[update_manager timelapse]\ntype: git_repo\n", "update_manager timelapse", true},
        {"[spoolman_extra]\nkey: value\n", "spoolman", false},
        {"[spoolman]   \nserver: http://localhost:7912\n", "spoolman", true},
        {"[spoolman]\r\nserver: http://localhost:7912\r\n", "spoolman", true},
        {"  [spoolman]\nserver: http://localhost:7912\n", "spoolman", true},
        // A bare name and a spaced variant of it never satisfy each other
        {"[update_manager mainsail]\n", "update_manager", false},
        {"[update_manager]\n", "update_manager mainsail", false},
    };
    for (const Row& r : rows) {
        INFO("content: " << r.content << " section: " << r.section);
        CHECK(MoonrakerConfigManager::has_section(r.content, r.section) == r.expected);
    }
}

// add_section

TEST_CASE("add_section appends a section with its entries in order", "[config_manager]") {
    SECTION("after existing content, with a comment line") {
        auto result = MoonrakerConfigManager::add_section(
            "[server]\nhost: localhost\n", "spoolman",
            {{"server", "http://localhost:7912"}, {"sync_rate", "5"}}, "Added by HelixScreen");
        CHECK(MoonrakerConfigManager::has_section(result, "spoolman"));
        CHECK(MoonrakerConfigManager::has_section(result, "server"));
        CHECK(result.find("# Added by HelixScreen") != std::string::npos);
        CHECK(result.find("server: http://localhost:7912") != std::string::npos);
        CHECK(result.find("sync_rate: 5") != std::string::npos);
    }
    SECTION("into empty content, entries in order, no comment line when none given") {
        auto result = MoonrakerConfigManager::add_section(
            "", "spoolman",
            {{"server", "http://localhost:7912"}, {"sync_rate", "5"}, {"connection_timeout", "30"}},
            "");
        CHECK(MoonrakerConfigManager::has_section(result, "spoolman"));
        size_t server_pos = result.find("server: http://localhost:7912");
        size_t sync_pos = result.find("sync_rate: 5");
        size_t timeout_pos = result.find("connection_timeout: 30");
        REQUIRE(server_pos != std::string::npos);
        CHECK(server_pos < sync_pos);
        CHECK(sync_pos < timeout_pos);
        CHECK(timeout_pos != std::string::npos);
        CHECK(result.find('#') == std::string::npos);
    }
    SECTION("with no entries") {
        CHECK(MoonrakerConfigManager::has_section(
            MoonrakerConfigManager::add_section("", "spoolman", {}, ""), "spoolman"));
    }
}

// Timelapse install calls add_section() repeatedly and relies on it NOT
// rewriting an existing section; upsert_section() is the opt-in update path.
TEST_CASE("add_section leaves an existing section untouched", "[config_manager][upsert]") {
    std::string content = "[spoolman]\nserver: http://192.168.1.58:7912\n";
    auto result = MoonrakerConfigManager::add_section(content, "spoolman",
                                                      {{"server", "http://192.168.1.56:7912"}}, "");
    CHECK(result == content);
}

// remove_section

TEST_CASE("remove_section deletes the section, its entries and its comment block",
          "[config_manager]") {
    struct Row {
        const char* name;
        std::string content;
        const char* section;
        std::vector<const char*> kept_sections;
        std::vector<const char*> gone_text;
    };
    const Row rows[] = {
        {"at the end of the file",
         "[server]\nhost: localhost\n\n[spoolman]\nserver: http://localhost:7912\n",
         "spoolman",
         {"server"},
         {"server: http://localhost:7912"}},
        {"with its preceding comment",
         "[server]\nhost: localhost\n\n# Added by HelixScreen\n[spoolman]\nserver: "
         "http://localhost:7912\n",
         "spoolman",
         {"server"},
         {"Added by HelixScreen"}},
        {"between other sections",
         "[server]\nhost: localhost\n\n[spoolman]\nserver: "
         "http://localhost:7912\n\n[authorization]\nenabled: true\n",
         "spoolman",
         {"server", "authorization"},
         {}},
        {"with spaces in its name",
         "[update_manager timelapse]\ntype: git_repo\npath: ~/timelapse\n\n[server]\nhost: "
         "localhost\n",
         "update_manager timelapse",
         {"server"},
         {}},
        {"just added by add_section",
         MoonrakerConfigManager::add_section("[server]\nhost: localhost\n", "spoolman",
                                             {{"server", "http://localhost:7912"}},
                                             "Added by HelixScreen"),
         "spoolman",
         {"server"},
         {}},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto result = MoonrakerConfigManager::remove_section(r.content, r.section);
            CHECK_FALSE(MoonrakerConfigManager::has_section(result, r.section));
            for (const char* kept : r.kept_sections) {
                CHECK(MoonrakerConfigManager::has_section(result, kept));
            }
            for (const char* gone : r.gone_text) {
                CHECK(result.find(gone) == std::string::npos);
            }
        }
    }

    SECTION("a missing section is a no-op") {
        std::string content = "[server]\nhost: localhost\n";
        CHECK(MoonrakerConfigManager::remove_section(content, "spoolman") == content);
    }
}

// has_include_line, add_include_line, get_section_value

// The K2 needs `[include /mnt/UDISK/printer_data/config/helixscreen.conf]` in a vendor
// moonraker.conf under /usr/share/moonraker: a bare "helixscreen.conf" there resolves
// against the vendor directory, and Moonraker refuses to start on an include it cannot match.
TEST_CASE("has_include_line finds only an uncommented include of exactly that target",
          "[config_manager][include_line]") {
    const std::string relative = "helixscreen.conf";
    const std::string absolute = "/mnt/UDISK/printer_data/config/helixscreen.conf";
    struct Row {
        std::string content;
        std::string target;
        bool expected;
    };
    const Row rows[] = {
        {"[include helixscreen.conf]\n[server]\nhost: localhost\n", relative, true},
        {"[server]\nhost: localhost\n", relative, false},
        {"# [include helixscreen.conf]\n[server]\nhost: localhost\n", relative, false},
        {"[server]\nhost: 0.0.0.0\n[include " + absolute + "]\n", absolute, true},
        // The K2 trap: a relative include exists and points somewhere else entirely
        {"[include helixscreen.conf]\n[server]\n", absolute, false},
        {"[include " + absolute + "]\n", relative, false},
    };
    for (const Row& r : rows) {
        INFO("content: " << r.content << " target: " << r.target);
        CHECK(MoonrakerConfigManager::has_include_line(r.content, r.target) == r.expected);
    }
}

TEST_CASE("add_include_line inserts once, after leading comments, before the first section",
          "[config_manager][include_line]") {
    for (const std::string target :
         {"helixscreen.conf", "/mnt/UDISK/printer_data/config/helixscreen.conf"}) {
        CAPTURE(target);
        const std::string out = MoonrakerConfigManager::add_include_line(
            "# vendor config\n[server]\nhost: 0.0.0.0\n", target);
        const size_t include_pos = out.find("[include " + target + "]");
        REQUIRE(include_pos != std::string::npos);
        CHECK(out.find("# vendor config") < include_pos);
        CHECK(include_pos < out.find("[server]"));
        CHECK(out.find("host: 0.0.0.0") != std::string::npos);
        CHECK(MoonrakerConfigManager::add_include_line(out, target) == out);
        CHECK(MoonrakerConfigManager::has_include_line(
            MoonrakerConfigManager::add_include_line("", target), target));
    }
    // With no target named, both default to helixscreen.conf
    CHECK(MoonrakerConfigManager::has_include_line(MoonrakerConfigManager::add_include_line("")));
}

TEST_CASE("get_section_value reads a key inside its own section only", "[config_manager]") {
    struct Row {
        const char* content;
        const char* section;
        const char* key;
        const char* expected; // "" = not found
    };
    const Row rows[] = {
        {"[spoolman]\nserver: http://localhost:7912\nsync_rate: 5\n", "spoolman", "server",
         "http://localhost:7912"},
        {"[spoolman]\nserver  :  http://localhost:7912\n", "spoolman", "server",
         "http://localhost:7912"},
        {"[spoolman]\nserver: http://localhost:7912\n", "spoolman", "missing_key", ""},
        {"[server]\nhost: localhost\n", "spoolman", "server", ""},
        // 'host' lives in [server], not [spoolman]
        {"[server]\nhost: localhost\n\n[spoolman]\nserver: http://localhost:7912\n", "spoolman",
         "host", ""},
    };
    for (const Row& r : rows) {
        INFO("content: " << r.content << " key: " << r.key);
        CHECK(MoonrakerConfigManager::get_section_value(r.content, r.section, r.key) == r.expected);
    }
}

// upsert_section: updating an existing section in place. add_section() returns
// early when the section exists, so changing a configured URL needs this path.

TEST_CASE("upsert_section writes keys into the target section and nothing else",
          "[config_manager][upsert]") {
    using Kv = std::vector<std::pair<std::string, std::string>>;
    struct Value {
        const char* section;
        const char* key;
        const char* expected; // "" = absent
    };
    struct Row {
        const char* name;
        std::string content;
        Kv entries;
        std::vector<Value> values;
        std::vector<const char*> kept_text;
        std::vector<const char*> gone_text;
    };
    const Kv new_server = {{"server", "http://new:7912"}};
    const Row rows[] = {
        // The stale value is gone entirely, not merely shadowed
        {"an existing key is updated",
         "[spoolman]\nserver: http://192.168.1.58:7912\n",
         {{"server", "http://192.168.1.56:7912"}},
         {{"spoolman", "server", "http://192.168.1.56:7912"}},
         {},
         {"192.168.1.58"}},
        {"unrelated sections and their keys survive",
         "[server]\nhost: localhost\nport: 7125\n\n[spoolman]\nserver: http://old:7912\n\n"
         "[authorization]\ntrusted_clients: 192.168.1.0/24\n",
         new_server,
         {{"server", "host", "localhost"},
          {"server", "port", "7125"},
          {"authorization", "trusted_clients", "192.168.1.0/24"},
          {"spoolman", "server", "http://new:7912"}},
         {},
         {}},
        {"unrelated keys inside the section survive",
         "[spoolman]\nserver: http://old:7912\nsync_rate: 5\n",
         new_server,
         {{"spoolman", "sync_rate", "5"}, {"spoolman", "server", "http://new:7912"}},
         {},
         {}},
        // A new key lands inside [spoolman], not in the section after it
        {"a missing key is appended to the section",
         "[spoolman]\nserver: http://old:7912\n\n[server]\nhost: localhost\n",
         {{"server", "http://new:7912"}, {"sync_rate", "10"}},
         {{"spoolman", "server", "http://new:7912"},
          {"spoolman", "sync_rate", "10"},
          {"server", "sync_rate", ""},
          {"server", "host", "localhost"}},
         {},
         {}},
        {"a same-named key in another section is left alone",
         "[some_other]\nserver: keep-me\n\n[spoolman]\nserver: http://old:7912\n",
         new_server,
         {{"some_other", "server", "keep-me"}, {"spoolman", "server", "http://new:7912"}},
         {},
         {}},
        {"comments in and above the section survive",
         "# Spoolman - added by HelixScreen\n[spoolman]\n# the server URL\nserver: "
         "http://old:7912\n",
         new_server,
         {{"spoolman", "server", "http://new:7912"}},
         {"# Spoolman - added by HelixScreen", "# the server URL"},
         {}},
        {"a header with no keys",
         "[spoolman]\n",
         new_server,
         {{"spoolman", "server", "http://new:7912"}},
         {},
         {}},
        {"empty content", "", new_server, {{"spoolman", "server", "http://new:7912"}}, {}, {}},
        // A bare line with no colon is neither a crash nor swallowed
        {"a malformed line is kept",
         "[spoolman]\nthis line has no colon\nserver: http://old:7912\n",
         new_server,
         {{"spoolman", "server", "http://new:7912"}},
         {"this line has no colon"},
         {}},
        {"an updated key keeps its indentation",
         "[spoolman]\n    server: http://old:7912\n",
         new_server,
         {},
         {"    server: http://new:7912"},
         {}},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto result =
                MoonrakerConfigManager::upsert_section(r.content, "spoolman", r.entries, "");
            // Exactly one header, whatever the input held
            size_t first = result.find("[spoolman]");
            REQUIRE(first != std::string::npos);
            CHECK(result.find("[spoolman]", first + 1) == std::string::npos);
            for (const Value& v : r.values) {
                INFO("[" << v.section << "] " << v.key);
                CHECK(MoonrakerConfigManager::get_section_value(result, v.section, v.key) ==
                      v.expected);
            }
            for (const char* text : r.kept_text) {
                CHECK(result.find(text) != std::string::npos);
            }
            for (const char* text : r.gone_text) {
                CHECK(result.find(text) == std::string::npos);
            }
        }
    }
}

TEST_CASE("upsert_section adds a missing section and is stable on a second pass",
          "[config_manager][upsert]") {
    SECTION("a missing section is added with its comment") {
        auto result = MoonrakerConfigManager::upsert_section(
            "[server]\nhost: localhost\n", "spoolman", {{"server", "http://localhost:7912"}},
            "Added by HelixScreen");
        CHECK(MoonrakerConfigManager::get_section_value(result, "spoolman", "server") ==
              "http://localhost:7912");
        CHECK(result.find("# Added by HelixScreen") != std::string::npos);
        CHECK(MoonrakerConfigManager::has_section(result, "server"));
    }
    SECTION("an unchanged value rewrites nothing") {
        std::string content = "[spoolman]\nserver: http://same:7912\n";
        auto once = MoonrakerConfigManager::upsert_section(content, "spoolman",
                                                           {{"server", "http://same:7912"}}, "");
        auto twice = MoonrakerConfigManager::upsert_section(once, "spoolman",
                                                            {{"server", "http://same:7912"}}, "");
        CHECK(once == twice);
        CHECK(MoonrakerConfigManager::get_section_value(twice, "spoolman", "server") ==
              "http://same:7912");
    }
    SECTION("content without a trailing newline gains one") {
        auto result = MoonrakerConfigManager::upsert_section(
            "[spoolman]\nserver: http://old:7912", "spoolman", {{"server", "http://new:7912"}}, "");
        CHECK(MoonrakerConfigManager::get_section_value(result, "spoolman", "server") ==
              "http://new:7912");
        CHECK(result.back() == '\n');
    }
}

// resolve_config_upload_location: can the file API write the config Moonraker
// actually loads? On stock Creality K2, config_file is
// /usr/share/moonraker/moonraker.conf while data_path is /mnt/UDISK/printer_data.

TEST_CASE("resolve_config_upload_location finds the config under data_path/config",
          "[config_manager][config_path]") {
    struct Row {
        const char* name;
        const char* config_file;
        const char* data_path;
        bool uploadable;
        const char* subdir;
        const char* filename;
    };
    const Row rows[] = {
        {"the standard Klipper layout", "/home/pi/printer_data/config/moonraker.conf",
         "/home/pi/printer_data", true, "", "moonraker.conf"},
        {"a nested subdirectory", "/home/pi/printer_data/config/subdir/moonraker.conf",
         "/home/pi/printer_data", true, "subdir", "moonraker.conf"},
        {"a trailing slash on data_path", "/home/pi/printer_data/config/moonraker.conf",
         "/home/pi/printer_data/", true, "", "moonraker.conf"},
        {"a non-default filename", "/home/pi/printer_data/config/moonraker-alt.conf",
         "/home/pi/printer_data", true, "", "moonraker-alt.conf"},
        // Stock Creality K2: Moonraker reads a file the file API cannot reach
        {"a config outside data_path", "/usr/share/moonraker/moonraker.conf",
         "/mnt/UDISK/printer_data", false, "", ""},
        // A naive string-prefix test would accept this
        {"a lookalike prefix", "/home/pi/printer_data_old/config/moonraker.conf",
         "/home/pi/printer_data", false, "", ""},
        // data_path/moonraker.conf is outside the file API's "config" root
        {"a config directly under data_path", "/home/pi/printer_data/moonraker.conf",
         "/home/pi/printer_data", false, "", ""},
        {"no config file", "", "/home/pi/printer_data", false, "", ""},
        {"no data_path", "/home/pi/printer_data/config/moonraker.conf", "", false, "", ""},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto info =
                MoonrakerConfigManager::resolve_config_upload_location(r.config_file, r.data_path);
            REQUIRE(info.uploadable == r.uploadable);
            if (!r.uploadable) {
                CHECK_FALSE(info.error.empty());
                continue;
            }
            CHECK(info.error.empty());
            CHECK(info.upload_subdir == r.subdir);
            CHECK(info.config_filename == r.filename);
            const std::string subdir = r.subdir;
            CHECK(info.path_for("helixscreen.conf") ==
                  (subdir.empty() ? "helixscreen.conf" : subdir + "/helixscreen.conf"));
        }
    }

    SECTION("the error names the unreachable path so the user can act on it") {
        auto info = MoonrakerConfigManager::resolve_config_upload_location(
            "/usr/share/moonraker/moonraker.conf", "/mnt/UDISK/printer_data");
        CHECK(info.error.find("/usr/share/moonraker/moonraker.conf") != std::string::npos);
    }
}

// server.config files[] handling — detecting an unreachable config WITHOUT
// needing an absolute path.
//
// Most Moonraker builds (verified on stock Creality K2, 2026-07) expose neither
// config.server.config_file nor config.server.data_path, and report files[] as
// bare relative names:
//   files: [ { "filename": "moonraker.conf",
//              "sections": ["server","file_manager","database","data_store",
//                           "machine","authorization","octoprint_compat","history"] } ]
// Reachability therefore has to be proven by content, not by path.

// The exact files[] entry captured from stock Creality K2 firmware.
static std::vector<helix::LoadedConfigFile> k2_server_config_files() {
    return {{"moonraker.conf",
             {"server", "file_manager", "database", "data_store", "machine", "authorization",
              "octoprint_compat", "history"}}};
}

// files[] captured live from each device on 2026-08-09. Moonraker reports the
// config chain root-first, then in include order — confirmed on all six.

// COSMOS 26.07.0, Elegoo Centauri Carbon. Root defines NO sections.
static std::vector<helix::LoadedConfigFile> cosmos_server_config_files() {
    return {{"moonraker.conf", {}},
            {"helixscreen.conf", {"spoolman"}},
            {"moonraker-readonly/moonraker.conf",
             {"server", "machine", "file_manager", "authorization", "octoprint_compat", "history",
              "announcements", "webcam webcam"}}};
}

// The exact files[] chain reported by the CB1.
static std::vector<helix::LoadedConfigFile> cb1_server_config_files() {
    return {{"moonraker.conf",
             {"server", "authorization", "octoprint_compat", "file_manager", "history", "spoolman",
              "update_manager", "update_manager mainsail", "update_manager mainsail-config",
              "update_manager Klipper-Adaptive-Meshing-Purging", "update_manager led_effect",
              "update_manager klipper_auto_speed", "update_manager klipper_tmc_autotune",
              "update_manager Klippain-ShakeTune", "update_manager update_klipper_and_mcus",
              "update_manager afc-software", "update_manager helixscreen"}},
            {"moonraker-obico-update.cfg", {"update_manager moonraker-obico"}}};
}

// Which loaded file proves reachability, and which one is written (#1242).
//
// The primary is the one defining [server], whose rich section list the content
// check verifies against. The write target is the root: Moonraker reports the chain
// root-first. On COSMOS 26.07.0 (Elegoo Centauri Carbon) they differ, and [server]
// sits in a vendor directory the firmware replaces on upgrade.
TEST_CASE("select the primary and the root config file from the loaded chain",
          "[config_manager][config_path][1242]") {
    struct Row {
        const char* name;
        std::vector<helix::LoadedConfigFile> files;
        int primary;
        int root;
    };
    const Row rows[] = {
        {"K2, a single file", k2_server_config_files(), 0, 0},
        {"COSMOS, the root defines nothing", cosmos_server_config_files(), 2, 0},
        {"CB1, an included .cfg", cb1_server_config_files(), 0, 0},
        {"Snapmaker U1, five includes after the root",
         {{"moonraker.conf", {"server", "file_manager", "machine"}},
          {"extended/moonraker/00_keep.cfg", {}},
          {"extended/moonraker/01_timelapse_stub.cfg", {"timelapse"}}},
         0,
         0},
        {"AD5M, an absolute root with a mod_data include",
         {{"/root/printer_data/config/moonraker.conf", {"server", "machine"}},
          {"/root/printer_data/config/mod_data/user.moonraker.conf", {"spoolman"}}},
         0,
         0},
        {"[server] in the second file",
         {{"helixscreen.conf", {"spoolman"}}, {"moonraker.conf", {"server", "file_manager"}}},
         1,
         0},
        {"no [server] anywhere", {{"a.conf", {"history"}}, {"b.conf", {"spoolman"}}}, 0, 0},
        {"no entries", {}, -1, -1},
        {"a nameless entry only", {{"", {"server"}}}, -1, -1},
        {"a nameless entry ahead of the root", {{"", {}}, {"moonraker.conf", {"server"}}}, 1, 1},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(MoonrakerConfigManager::select_primary_config_index(r.files) == r.primary);
        CHECK(MoonrakerConfigManager::select_root_config_index(r.files) == r.root);
    }
}

TEST_CASE("list_sections ignores comments and keeps spaced names whole",
          "[config_manager][config_path]") {
    const std::vector<std::string> expected = {"server", "include a.conf",
                                               "update_manager mainsail-config"};
    CHECK(
        MoonrakerConfigManager::list_sections(
            "[server]\nhost: x\n# [nope]\n[include a.conf]\n[update_manager mainsail-config]\n") ==
        expected);
    CHECK(MoonrakerConfigManager::list_sections("").empty());
}

// Standard Fluidd/Mainsail layout — verified against a real CB1/Voron
// (192.168.1.112, 2026-07). This is the "must keep working, must not emit a
// spurious error" side of the detection, and it is materially more complex than
// the K2 fixture: a two-entry config chain, section names containing spaces, and
// an [include] line present in the file text but absent from files[] sections.

// The actual on-disk text of the CB1's ~/printer_data/config/moonraker.conf.
// Note [include moonraker-obico-update.cfg], which Moonraker does NOT report as a
// section of moonraker.conf — it reports the included file as its own files[] entry.
static std::string cb1_moonraker_conf_text() {
    return "[server]\nhost: 0.0.0.0\n"
           "[authorization]\nforce_logins: False\n"
           "[octoprint_compat]\n"
           "[file_manager]\n"
           "[history]\n"
           "[spoolman]\nserver: http://192.168.1.58:7912\n"
           "[update_manager]\nchannel: dev\n"
           "[update_manager mainsail]\n"
           "[update_manager mainsail-config]\n"
           "[update_manager Klipper-Adaptive-Meshing-Purging]\n"
           "[update_manager led_effect]\n"
           "[update_manager klipper_auto_speed]\n"
           "[update_manager klipper_tmc_autotune]\n"
           "[update_manager Klippain-ShakeTune]\n"
           "[update_manager update_klipper_and_mcus]\n"
           "[update_manager afc-software]\n"
           "[include moonraker-obico-update.cfg]\n"
           "[update_manager helixscreen]\n";
}

TEST_CASE("CB1: upsert targets a spaced section name precisely", "[config_manager][upsert]") {
    auto result = MoonrakerConfigManager::upsert_section(
        cb1_moonraker_conf_text(), "update_manager mainsail", {{"origin", "https://new"}}, "");
    CHECK(MoonrakerConfigManager::get_section_value(result, "update_manager mainsail", "origin") ==
          "https://new");
    // The bare [update_manager] section must not have been touched.
    CHECK(MoonrakerConfigManager::get_section_value(result, "update_manager", "channel") == "dev");
    CHECK(MoonrakerConfigManager::get_section_value(result, "update_manager", "origin").empty());
}

// Choosing WHERE [spoolman] is written.
//
// A config that already defines [spoolman] natively (verified on the CB1) must be
// updated in place. Writing our own helixscreen.conf and [include]-ing it would
// leave Moonraker with two [spoolman] sections — the same "I configured it and it
// wouldn't take" symptom, reached by a different route.
//
// Mirrors SpoolmanOverlay's decision: >1 defining file -> ambiguous (refuse),
// exactly 1 -> update that file in place, 0 -> helixscreen.conf + [include].

namespace {
enum class SpoolmanTarget { Ambiguous, InPlace, IncludeFile };

struct SpoolmanPlan {
    SpoolmanTarget mode;
    std::string target;
};

SpoolmanPlan decide_spoolman_target(const std::vector<helix::LoadedConfigFile>& files) {
    auto defining = MoonrakerConfigManager::find_files_defining_section(files, "spoolman");
    if (defining.size() > 1)
        return {SpoolmanTarget::Ambiguous, ""};
    if (defining.size() == 1)
        return {SpoolmanTarget::InPlace, files[defining[0]].filename};
    int primary = MoonrakerConfigManager::select_primary_config_index(files);
    return {SpoolmanTarget::IncludeFile,
            primary >= 0 ? files[static_cast<size_t>(primary)].filename : ""};
}
} // namespace

TEST_CASE("find_files_defining_section locates the defining file", "[config_manager][target]") {
    auto files = cb1_server_config_files();
    auto hits = MoonrakerConfigManager::find_files_defining_section(files, "spoolman");
    REQUIRE(hits.size() == 1);
    CHECK(files[hits[0]].filename == "moonraker.conf");

    CHECK(MoonrakerConfigManager::find_files_defining_section(files, "not_a_section").empty());
}

TEST_CASE("CB1 shape: native [spoolman] is updated in place", "[config_manager][target]") {
    auto plan = decide_spoolman_target(cb1_server_config_files());
    CHECK(plan.mode == SpoolmanTarget::InPlace);
    CHECK(plan.target == "moonraker.conf");
}

TEST_CASE("CB1 shape: in-place write changes the URL and adds no include",
          "[config_manager][target]") {
    auto files = cb1_server_config_files();
    auto result = MoonrakerConfigManager::upsert_section(cb1_moonraker_conf_text(), "spoolman",
                                                         {{"server", "http://192.168.1.56:7912"}},
                                                         "Spoolman - added by HelixScreen");

    CHECK(MoonrakerConfigManager::get_section_value(result, "spoolman", "server") ==
          "http://192.168.1.56:7912");
    CHECK(result.find("192.168.1.58") == std::string::npos);
    // No include is introduced, and helixscreen.conf plays no part.
    CHECK_FALSE(MoonrakerConfigManager::has_include_line(result));
    // Exactly one [spoolman], and the rest of the config survives.
    size_t first = result.find("[spoolman]");
    CHECK(result.find("[spoolman]", first + 1) == std::string::npos);
    CHECK(defines_all(result, files[0].sections));
}

TEST_CASE("fresh shape: no [spoolman] anywhere uses the include flow", "[config_manager][target]") {
    std::vector<helix::LoadedConfigFile> fresh = {
        {"moonraker.conf", {"server", "file_manager", "history"}}};
    auto plan = decide_spoolman_target(fresh);
    CHECK(plan.mode == SpoolmanTarget::IncludeFile);
    CHECK(plan.target == "moonraker.conf");
}

TEST_CASE("ambiguous shape: two loaded files defining [spoolman] is refused",
          "[config_manager][target]") {
    std::vector<helix::LoadedConfigFile> ambiguous = {{"moonraker.conf", {"server", "spoolman"}},
                                                      {"helixscreen.conf", {"spoolman"}}};
    auto plan = decide_spoolman_target(ambiguous);
    CHECK(plan.mode == SpoolmanTarget::Ambiguous);

    auto hits = MoonrakerConfigManager::find_files_defining_section(ambiguous, "spoolman");
    REQUIRE(hits.size() == 2);
    CHECK(ambiguous[hits[0]].filename == "moonraker.conf");
    CHECK(ambiguous[hits[1]].filename == "helixscreen.conf");
}

TEST_CASE("migration shape: native [spoolman] plus our own loaded one is ambiguous",
          "[config_manager][target]") {
    // Anyone who already ran the broken flow against a config with a native
    // [spoolman] ends up here. Because helixscreen.conf is loaded via the include
    // it appears in files[] and is counted, so we refuse rather than silently
    // reintroducing the duplicate.
    std::vector<helix::LoadedConfigFile> migration = {
        {"moonraker.conf",
         {"server", "authorization", "file_manager", "history", "spoolman", "update_manager"}},
        {"helixscreen.conf", {"spoolman"}}};
    auto plan = decide_spoolman_target(migration);
    CHECK(plan.mode == SpoolmanTarget::Ambiguous);
}

TEST_CASE("idempotence: fresh setup converges after a second run", "[config_manager][target]") {
    std::vector<helix::LoadedConfigFile> fresh = {
        {"moonraker.conf", {"server", "file_manager", "history"}}};

    // run 1: include flow
    REQUIRE(decide_spoolman_target(fresh).mode == SpoolmanTarget::IncludeFile);
    std::string moonraker = "[server]\nhost: 0.0.0.0\n[file_manager]\n[history]\n";
    std::string helix = MoonrakerConfigManager::upsert_section(
        "", "spoolman", {{"server", "http://a:7912"}}, "Spoolman - added by HelixScreen");
    moonraker = MoonrakerConfigManager::add_include_line(moonraker);
    REQUIRE(MoonrakerConfigManager::has_include_line(moonraker));

    // After the restart Moonraker loads helixscreen.conf, so it appears in files[].
    std::vector<helix::LoadedConfigFile> after_run1 = {
        {"moonraker.conf", {"server", "file_manager", "history"}},
        {"helixscreen.conf", {"spoolman"}}};

    // run 2: in place on helixscreen.conf, moonraker.conf untouched
    auto plan2 = decide_spoolman_target(after_run1);
    CHECK(plan2.mode == SpoolmanTarget::InPlace);
    CHECK(plan2.target == "helixscreen.conf");

    const std::string moonraker_before = moonraker;
    helix = MoonrakerConfigManager::upsert_section(helix, "spoolman", {{"server", "http://a:7912"}},
                                                   "Spoolman - added by HelixScreen");
    CHECK(moonraker == moonraker_before);

    // No accumulation of includes or sections.
    size_t inc = moonraker.find("[include helixscreen.conf]");
    CHECK(moonraker.find("[include helixscreen.conf]", inc + 1) == std::string::npos);
    size_t sec = helix.find("[spoolman]");
    CHECK(helix.find("[spoolman]", sec + 1) == std::string::npos);

    // run 3 is byte-identical
    auto run3 = MoonrakerConfigManager::upsert_section(
        helix, "spoolman", {{"server", "http://a:7912"}}, "Spoolman - added by HelixScreen");
    CHECK(run3 == helix);
}

// Display and Remove act on the file that actually defines [spoolman].
//
// Neither path may assume helixscreen.conf. On a natively-configured Moonraker
// (CB1) that would blank the URL display and, far worse, make Remove no-op
// against helixscreen.conf while reporting success and leaving the real
// [spoolman] in place: a false success, like "reported connected, wasn't".
//
// TEST_MIRROR_OK: simulate_remove() below stands in for
// SpoolmanOverlay::remove_spoolman_config()'s dispatch on the shared resolution
// (Ambiguous / Unreachable -> refuse, Undefined -> nothing to remove, Defined ->
// delete from the resolved file). The overlay reaches that switch only through
// resolve_spoolman_target(), which is a chain of Moonraker HTTP round-trips on a
// live overlay, so the four statuses are constructed here instead. Every decision
// the simulation makes is delegated: find_files_defining_section() picks the
// target and remove_section() produces the text -- the stand-in supplies only the
// order the statuses are checked in. Residual gap: reordering the overlay switch
// would not fail these tests.

namespace {
enum class RemoveOutcome { Removed, NothingToRemove, RefusedAmbiguous, RefusedUnreachable };

struct RemoveResult {
    RemoveOutcome outcome;
    std::string target;      ///< file written (Removed only)
    std::string new_content; ///< resulting text (Removed only)
};

// `reachable` models the content-verification step: false = the K2 case, where the
// loaded config is not addressable through the file API's config root.
RemoveResult simulate_remove(const std::vector<helix::LoadedConfigFile>& files,
                             const std::map<std::string, std::string>& disk, bool reachable) {
    auto defining = MoonrakerConfigManager::find_files_defining_section(files, "spoolman");
    if (defining.size() > 1)
        return {RemoveOutcome::RefusedAmbiguous, "", ""};
    if (!reachable)
        return {RemoveOutcome::RefusedUnreachable, "", ""};
    if (defining.empty())
        return {RemoveOutcome::NothingToRemove, "", ""};

    const std::string& target = files[defining[0]].filename;
    auto it = disk.find(target);
    if (it == disk.end())
        return {RemoveOutcome::RefusedUnreachable, "", ""};
    return {RemoveOutcome::Removed, target,
            MoonrakerConfigManager::remove_section(it->second, "spoolman")};
}
} // namespace

TEST_CASE("CB1 display: URL comes from the native moonraker.conf, not blank",
          "[config_manager][target]") {
    auto files = cb1_server_config_files();
    auto defining = MoonrakerConfigManager::find_files_defining_section(files, "spoolman");
    REQUIRE(defining.size() == 1);
    CHECK(files[defining[0]].filename == "moonraker.conf");

    // The overlay reads the value out of the resolved file's content.
    auto url =
        MoonrakerConfigManager::get_section_value(cb1_moonraker_conf_text(), "spoolman", "server");
    CHECK(url == "http://192.168.1.58:7912");
    CHECK_FALSE(url.empty()); // reading from helixscreen.conf instead would yield an empty URL

    // ...and an absent file really does come up empty.
    CHECK(MoonrakerConfigManager::get_section_value("", "spoolman", "server").empty());
}

TEST_CASE("CB1 remove: deletes the native section, config no longer defines [spoolman]",
          "[config_manager][target]") {
    auto files = cb1_server_config_files();
    std::map<std::string, std::string> disk = {{"moonraker.conf", cb1_moonraker_conf_text()}};

    auto r = simulate_remove(files, disk, /*reachable=*/true);
    REQUIRE(r.outcome == RemoveOutcome::Removed);
    CHECK(r.target == "moonraker.conf");
    CHECK_FALSE(MoonrakerConfigManager::has_section(r.new_content, "spoolman"));
    CHECK(MoonrakerConfigManager::get_section_value(r.new_content, "spoolman", "server").empty());
    // Everything else in the config survives the removal.
    CHECK(MoonrakerConfigManager::has_section(r.new_content, "server"));
    CHECK(MoonrakerConfigManager::has_section(r.new_content, "update_manager mainsail"));
    CHECK(r.new_content.find("[include moonraker-obico-update.cfg]") != std::string::npos);
}

TEST_CASE("include-flow remove: still deletes from helixscreen.conf", "[config_manager][target]") {
    std::vector<helix::LoadedConfigFile> files = {{"moonraker.conf", {"server", "file_manager"}},
                                                  {"helixscreen.conf", {"spoolman"}}};
    std::map<std::string, std::string> disk = {
        {"moonraker.conf", "[server]\n[file_manager]\n[include helixscreen.conf]\n"},
        {"helixscreen.conf", "[spoolman]\nserver: http://a:7912\n"}};

    auto r = simulate_remove(files, disk, /*reachable=*/true);
    REQUIRE(r.outcome == RemoveOutcome::Removed);
    CHECK(r.target == "helixscreen.conf");
    CHECK_FALSE(MoonrakerConfigManager::has_section(r.new_content, "spoolman"));
}

TEST_CASE("ambiguous remove: refuses and modifies neither file", "[config_manager][target]") {
    std::vector<helix::LoadedConfigFile> files = {{"moonraker.conf", {"server", "spoolman"}},
                                                  {"helixscreen.conf", {"spoolman"}}};
    const std::string moonraker = "[server]\n[spoolman]\nserver: http://native:7912\n";
    const std::string helix = "[spoolman]\nserver: http://ours:7912\n";
    std::map<std::string, std::string> disk = {{"moonraker.conf", moonraker},
                                               {"helixscreen.conf", helix}};

    auto r = simulate_remove(files, disk, /*reachable=*/true);
    CHECK(r.outcome == RemoveOutcome::RefusedAmbiguous);
    CHECK(r.target.empty());
    // Neither file was touched — both still define [spoolman].
    CHECK(disk["moonraker.conf"] == moonraker);
    CHECK(disk["helixscreen.conf"] == helix);
    CHECK(MoonrakerConfigManager::has_section(disk["moonraker.conf"], "spoolman"));
    CHECK(MoonrakerConfigManager::has_section(disk["helixscreen.conf"], "spoolman"));
}

TEST_CASE("unreachable remove: reports failure, never a false success",
          "[config_manager][target]") {
    // K2 shape: Moonraker loads a config we cannot address through the file API.
    auto files = k2_server_config_files();
    std::map<std::string, std::string> disk; // nothing under the writable config root

    auto r = simulate_remove(files, disk, /*reachable=*/false);
    CHECK(r.outcome == RemoveOutcome::RefusedUnreachable);
    CHECK(r.outcome != RemoveOutcome::Removed);
    CHECK(r.outcome != RemoveOutcome::NothingToRemove);
    CHECK(r.target.empty());
}

TEST_CASE("remove with no [spoolman] anywhere: nothing to remove, not success",
          "[config_manager][target]") {
    std::vector<helix::LoadedConfigFile> files = {
        {"moonraker.conf", {"server", "file_manager", "history"}}};
    std::map<std::string, std::string> disk = {
        {"moonraker.conf", "[server]\n[file_manager]\n[history]\n"}};

    auto r = simulate_remove(files, disk, /*reachable=*/true);
    CHECK(r.outcome == RemoveOutcome::NothingToRemove);
    CHECK(r.outcome != RemoveOutcome::Removed);
    CHECK(r.target.empty());
}

// Absolute filenames that still land inside the writable config root.
//
// Moonraker names each loaded file relative to the ROOT config file's parent
// directory (server.py `_handle_config_request` does `path.relative_to(cfg_parent)`
// and falls back to the full absolute path on ValueError). When the root config
// lives outside the file-manager's config root — a vendor moonraker.conf under
// /usr/share carrying `[include /mnt/UDISK/printer_data/config/helixscreen.conf]` —
// the included file is reported absolute even though it sits squarely inside the
// writable root and is perfectly addressable through the file API.
//
// So an absolute name inside the caller-supplied config root is accepted; with
// no root supplied every absolute name is refused.

TEST_CASE("config_path_from_relative accepts only paths inside the config root",
          "[config_manager][config_path][abs_root]") {
    const char* root = "/mnt/UDISK/printer_data/config";
    struct Row {
        const char* name;
        const char* filename;
        const char* root;
        bool uploadable;
        const char* subdir;
        const char* config_filename;
    };
    const Row rows[] = {
        {"a bare filename as reported by K2", "moonraker.conf", "", true, "", "moonraker.conf"},
        {"a subdirectory, no root", "subdir/moonraker.conf", "", true, "subdir", "moonraker.conf"},
        {"an absolute path, no root", "/usr/share/moonraker/moonraker.conf", "", false, "", ""},
        {"escaping, no root", "../outside/moonraker.conf", "", false, "", ""},
        {"an empty filename", "", "", false, "", ""},
        {"a file directly under the root", "/mnt/UDISK/printer_data/config/helixscreen.conf", root,
         true, "", "helixscreen.conf"},
        {"a subdirectory of the root", "/mnt/UDISK/printer_data/config/extra/user.conf", root, true,
         "extra", "user.conf"},
        {"a trailing slash on the root", "/mnt/UDISK/printer_data/config/helixscreen.conf",
         "/mnt/UDISK/printer_data/config/", true, "", "helixscreen.conf"},
        // A relative name is already relative to the root, even one that repeats it
        {"a relative name with a root", "moonraker.conf", root, true, "", "moonraker.conf"},
        {"a relative name with a subdirectory", "extended/moonraker/04_remote_screen.cfg",
         "/oem/printer_data/config", true, "extended/moonraker", "04_remote_screen.cfg"},
        // Stock K2: the loaded root config lives outside the writable area
        {"outside the root", "/usr/share/moonraker/moonraker.conf", root, false, "", ""},
        // The prefix has to end on a path boundary
        {"a sibling sharing the root's prefix",
         "/mnt/UDISK/printer_data/config_backup/helixscreen.conf", root, false, "", ""},
        {"a sibling, slashed root", "/mnt/UDISK/printer_data/config_backup/x.conf",
         "/mnt/UDISK/printer_data/config/", false, "", ""},
        // A directory is not a config file
        {"the root itself", "/mnt/UDISK/printer_data/config", root, false, "", ""},
        {"the root itself, slashed", "/mnt/UDISK/printer_data/config/", root, false, "", ""},
        {".. after the prefix", "/mnt/UDISK/printer_data/config/../secrets/moonraker.conf", root,
         false, "", ""},
        {"a relative name escaping the root", "../outside/moonraker.conf", root, false, "", ""},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto info = MoonrakerConfigManager::config_path_from_relative(r.filename, r.root);
            REQUIRE(info.uploadable == r.uploadable);
            CHECK(info.config_filename == r.config_filename);
            if (r.uploadable) {
                CHECK(info.error.empty());
                CHECK(info.upload_subdir == r.subdir);
                const std::string subdir = r.subdir;
                CHECK(info.path_for("helixscreen.conf") ==
                      (subdir.empty() ? "helixscreen.conf" : subdir + "/helixscreen.conf"));
            } else {
                CHECK_FALSE(info.error.empty());
            }
        }
    }

    // The refusal names the path, so the user can act on it. An omitted root is
    // an empty one.
    const char* vendor = "/usr/share/moonraker/moonraker.conf";
    const auto omitted = MoonrakerConfigManager::config_path_from_relative(vendor);
    CHECK_FALSE(omitted.uploadable);
    CHECK(omitted.error == MoonrakerConfigManager::config_path_from_relative(vendor, "").error);
    CHECK(omitted.error.find(vendor) != std::string::npos);
    CHECK(MoonrakerConfigManager::config_path_from_relative(vendor, root).error.find(vendor) !=
          std::string::npos);
}

// The U1's /server/config files[] BEFORE the confirming restart.
static std::vector<helix::LoadedConfigFile> u1_server_config_files() {
    return {{"moonraker.conf",
             {"server", "machine", "authorization", "octoprint_compat", "history", "zeroconf",
              "snapmakercloud", "exception_manager", "client_manager", "repeater", "mqtt",
              "update_manager", "update_manager helixscreen"}},
            {"extended/moonraker/00_keep.cfg", {}},
            {"extended/moonraker/01_timelapse_stub.cfg", {"timelapse"}},
            {"extended/moonraker/02_internal_camera.cfg", {"webcam case"}},
            {"extended/moonraker/03_usb_camera.cfg", {}},
            {"extended/moonraker/04_remote_screen.cfg", {"webcam gui"}}};
}

// The U1's actual on-disk moonraker.conf, in file order. [update_manager helixscreen]
// is genuinely gone; [include ...] is in the text but Moonraker never reports it as
// a section of the parent.
static std::string u1_moonraker_conf_text() {
    return "[server]\nhost: 0.0.0.0\n"
           "[machine]\nprovider: systemd_cli\n"
           "[authorization]\nforce_logins: False\n"
           "[octoprint_compat]\n"
           "[history]\n"
           "[zeroconf]\n"
           "[snapmakercloud]\n"
           "[exception_manager]\n"
           "[client_manager]\n"
           "[repeater]\n"
           "[mqtt]\n"
           "[include extended/moonraker/*.cfg]\n"
           "[update_manager]\nchannel: dev\n";
}

// Moonraker serves the section list it parsed at startup, so an edit since then
// makes the file disagree with it (a U1 whose uninstall removed
// [update_manager helixscreen] still reported it). An unrelated moonraker.conf
// shares the stock sections, so the tolerance is a count, not a fraction: one
// missing section always, a quarter of the list once that is more.
TEST_CASE("a config file is graded against the sections Moonraker reported",
          "[config_manager][config_path][drift]") {
    using Names = std::vector<std::string>;
    using helix::SectionMatch;
    struct Row {
        const char* name;
        std::string content;
        Names required;
        SectionMatch verdict;
        Names missing; ///< In reported order, verbatim
    };
    const Names k2 = k2_server_config_files()[0].sections;
    const std::string k2_text = "[server]\n[file_manager]\n[database]\n[data_store]\n[machine]\n"
                                "[authorization]\n[octoprint_compat]\n[history]\n";
    const std::string cb1_text = cb1_moonraker_conf_text();
    const Names cb1 = cb1_server_config_files()[0].sections;
    const Names eight = {"a", "b", "c", "d", "e", "f", "g", "h"};
    const Row rows[] = {
        {"K2 stray file", "[include helixscreen.conf]\n", k2, SectionMatch::Mismatch, k2},
        {"K2 decoy with only [server]", "[server]\nhost: 0.0.0.0\n", k2, SectionMatch::Mismatch,
         Names(k2.begin() + 1, k2.end())},
        {"K2 loaded config", k2_text, k2, SectionMatch::Match, {}},
        // Setup adds a section Moonraker never reported; a re-run must still accept it
        {"K2 with our include line",
         MoonrakerConfigManager::add_include_line(k2_text),
         k2,
         SectionMatch::Match,
         {}},
        {"CB1, spaced names and its own include", cb1_text, cb1, SectionMatch::Match, {}},
        {"CB1 with our include line",
         MoonrakerConfigManager::add_include_line(cb1_text),
         cb1,
         SectionMatch::Match,
         {}},
        {"CB1 included .cfg",
         "[update_manager moonraker-obico]\n",
         cb1_server_config_files()[1].sections,
         SectionMatch::Match,
         {}},
        {"U1 after the uninstall",
         u1_moonraker_conf_text(),
         u1_server_config_files()[0].sections,
         SectionMatch::Drifted,
         {"update_manager helixscreen"}},
        {"6 of 8, spaced names",
         "[server]\n[update_manager]\n[history]\n[machine]\n[database]\n[file_manager]\n",
         {"server", "update_manager mainsail", "update_manager", "history", "machine", "database",
          "file_manager", "update_manager helixscreen"},
         SectionMatch::Drifted,
         {"update_manager mainsail", "update_manager helixscreen"}},
        {"5 of 8", "[a]\n[b]\n[c]\n[d]\n[e]\n", eight, SectionMatch::Mismatch, {"f", "g", "h"}},
        {"8 of 12, a decoy with the stock set",
         "[server]\n[file_manager]\n[database]\n[data_store]\n[machine]\n[authorization]\n"
         "[history]\n[webcam]\n",
         {"server", "file_manager", "database", "data_store", "machine", "authorization", "history",
          "webcam", "update_manager mainsail", "update_manager fluidd", "job_queue",
          "announcements"},
         SectionMatch::Mismatch,
         {"update_manager mainsail", "update_manager fluidd", "job_queue", "announcements"}},
        {"2 of 3", "[a]\n[b]\n", {"a", "b", "c"}, SectionMatch::Drifted, {"c"}},
        {"1 of 3", "[a]\n", {"a", "b", "c"}, SectionMatch::Mismatch, {"b", "c"}},
        {"nothing present", "[other]\n", {"a", "b", "c"}, SectionMatch::Mismatch, {"a", "b", "c"}},
        {"nothing required", "[server]\n", {}, SectionMatch::Match, {}},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto grade =
            MoonrakerConfigManager::grade_config_candidate(r.content, r.required, false, false);
        CHECK(grade.match.verdict == r.verdict);
        CHECK(grade.match.missing == r.missing);
        CHECK(grade.match.total == r.required.size());
        CHECK(grade.match.matched == r.required.size() - r.missing.size());
        CHECK(grade.accepted == (r.verdict != SectionMatch::Mismatch));
    }
    CHECK(MoonrakerConfigManager::drift_tolerance(8) == 2);
    CHECK(MoonrakerConfigManager::drift_tolerance(3) == 1);
}

// SpoolmanOverlay::verify_config_reachable() accepts a candidate exactly when
// grade_config_candidate() does — everything else it owns is the retry recursion
// and the logging. Calling the grader keeps the accept/reject rule in one place,
// including the speculative and in-place rejections the two tests below pin.
namespace {
enum class VerifyOutcome { Proceed, Unreachable };

VerifyOutcome simulate_verify(const std::string& content, const std::vector<std::string>& required,
                              bool in_place = false, bool speculative = false) {
    return MoonrakerConfigManager::grade_config_candidate(content, required, in_place, speculative)
                   .accepted
               ? VerifyOutcome::Proceed
               : VerifyOutcome::Unreachable;
}
} // namespace

TEST_CASE("verify dispatch: an inferred path may not lean on drift tolerance",
          "[config_manager][config_path][drift]") {
    // Four reported sections with one absent is inside drift tolerance, so the
    // verdict alone would accept this file.
    const std::vector<std::string> required = {"server", "file_manager", "authorization",
                                               "octoprint_compat"};
    const std::string drifted = "[server]\n[file_manager]\n[authorization]\n";
    REQUIRE(MoonrakerConfigManager::classify_section_match(drifted, required).verdict ==
            helix::SectionMatch::Drifted);

    // A path derived from what Moonraker reported spends that tolerance...
    CHECK(simulate_verify(drifted, required) == VerifyOutcome::Proceed);
    // ...a guessed one may not: drift is indistinguishable from a wrong guess when
    // nothing tied the path to the reported name in the first place.
    CHECK(simulate_verify(drifted, required, /*in_place=*/false, /*speculative=*/true) ==
          VerifyOutcome::Unreachable);

    // A guessed path that matches exactly is still accepted.
    const std::string exact = "[server]\n[file_manager]\n[authorization]\n[octoprint_compat]\n";
    CHECK(simulate_verify(exact, required, /*in_place=*/false, /*speculative=*/true) ==
          VerifyOutcome::Proceed);
}

TEST_CASE("verify dispatch: an in-place rewrite target must define [spoolman]",
          "[config_manager][config_path][drift]") {
    const std::vector<std::string> required = {"server", "file_manager"};
    const std::string without = "[server]\n[file_manager]\n";
    const std::string with = "[server]\n[file_manager]\n[spoolman]\nserver: http://a:7912\n";

    // Not an in-place rewrite: the reported section list alone decides, and both
    // files satisfy it.
    CHECK(simulate_verify(without, required) == VerifyOutcome::Proceed);
    CHECK(simulate_verify(with, required) == VerifyOutcome::Proceed);

    // In place, the candidate was selected *because* some file defines [spoolman];
    // one that does not is a different file however well the rest lines up.
    CHECK(simulate_verify(without, required, /*in_place=*/true) == VerifyOutcome::Unreachable);
    CHECK(simulate_verify(with, required, /*in_place=*/true) == VerifyOutcome::Proceed);
}

// set_existing_value: the update_manager channel sync

TEST_CASE("set_existing_value rewrites only the stanza's existing channel line",
          "[config_manager][update_channel]") {
    const std::string head = "[server]\nhost: 0.0.0.0\n\n# HelixScreen Update Manager\n"
                             "[update_manager helixscreen]\ntype: web\n";
    const std::string tail = "repo: prestonbrown/helixscreen\npath: /opt/helixscreen\n\n"
                             "[update_manager timelapse]\ntype: git_repo\nchannel: dev\n";
    const std::string crlf = "[server]\r\nhost: 0.0.0.0\r\n[update_manager helixscreen]\r\n"
                             "type: web\r\n";
    const std::string stanza = "[update_manager helixscreen]\n";
    struct Row {
        const char* name;
        std::string content;
        const char* want;
        std::string expected;
    };
    auto unchanged = [](const char* name, const std::string& content, const char* want) {
        return Row{name, content, want, content};
    };
    const Row rows[] = {
        {"only that line changes", head + "channel: stable\n" + tail, "beta",
         head + "channel: beta\n" + tail},
        unchanged("already wanted", head + "channel: stable\n" + tail, "stable"),
        unchanged("spacing is not a difference", stanza + "channel:   beta  \n", "beta"),
        unchanged("the channel belongs to the next stanza",
                  stanza + "type: web\n[update_manager timelapse]\nchannel: stable\n", "beta"),
        unchanged("no stanza",
                  "[server]\nhost: 0.0.0.0\n[update_manager mainsail]\nchannel: stable\n", "beta"),
        unchanged("empty file", "", "beta"),
        unchanged("no channel line", stanza + "type: web\n", "beta"),
        unchanged("a commented-out channel", stanza + "#channel: stable\ntype: web\n", "beta"),
        {"at end of file, no newline added", "[server]\n\n" + stanza + "channel: beta", "stable",
         "[server]\n\n" + stanza + "channel: stable"},
        unchanged("CRLF, already wanted", crlf + "channel: stable\r\n", "stable"),
        {"CRLF rewritten", crlf + "channel: stable\r\n", "beta", crlf + "channel: beta\r\n"},
        unchanged("# comment, already wanted", stanza + "channel: beta  # pinned\n", "beta"),
        {"# comment is kept", stanza + "channel: beta  # pinned\n", "stable",
         stanza + "channel: stable  # pinned\n"},
        unchanged("; comment, already wanted", stanza + "channel: stable ; note\n", "stable"),
        {"; comment is kept", stanza + "channel: stable ; note\n", "beta",
         stanza + "channel: beta ; note\n"},
        unchanged("duplicate stanzas are left alone",
                  stanza + "channel: stable\n[server]\nhost: 0.0.0.0\n" + stanza + "type: web\n",
                  "beta"),
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(MoonrakerConfigManager::set_existing_value(r.content, "update_manager helixscreen",
                                                         "channel", r.want) == r.expected);
    }
}

// find_section_file: where Moonraker reads a section from

TEST_CASE("find_section_file names the file Moonraker reads the stanza from",
          "[config_manager][update_channel_sync]") {
    const std::string stanza = "[update_manager helixscreen]\ntype: web\nchannel: stable\n";
    const std::string server = "[server]\nhost: 0.0.0.0\n";
    struct Row {
        const char* name;
        std::map<std::string, std::string> files;
        const char* expected; ///< "" = no file
    };
    const Row rows[] = {
        {"moonraker.conf itself", {{"moonraker.conf", server + stanza}}, "moonraker.conf"},
        {"a direct include",
         {{"moonraker.conf", server + "[include mainsail.conf]\n"}, {"mainsail.conf", stanza}},
         "mainsail.conf"},
        {"a nested include",
         {{"moonraker.conf", "[include mainsail.conf]\n"},
          {"mainsail.conf", "[include helix/updates.conf]\n"},
          {"helix/updates.conf", stanza}},
         "helix/updates.conf"},
        // conf.d/a.conf names b.conf, which is conf.d/b.conf, never the root's b.conf
        {"an include resolves against the including file's directory",
         {{"moonraker.conf", "[include conf.d/a.conf]\n"},
          {"conf.d/a.conf", "[include b.conf]\n"},
          {"conf.d/b.conf", stanza},
          {"b.conf", "[server]\n"}},
         "conf.d/b.conf"},
        {"a glob include",
         {{"moonraker.conf", server + "[include conf.d/*.conf]\n"},
          {"conf.d/fluidd.conf", "[update_manager fluidd]\ntype: web\n"},
          {"conf.d/helix.conf", stanza}},
         "conf.d/helix.conf"},
        {"a single star never descends",
         {{"moonraker.conf", server + "[include conf.d/*.conf]\n"},
          {"conf.d/nested/other.conf", stanza}},
         ""},
        {"an include cycle",
         {{"moonraker.conf", "[include a.conf]\n"},
          {"a.conf", "[include b.conf]\n"},
          {"b.conf", "[include a.conf]\n" + stanza}},
         "b.conf"},
        {"a file including itself",
         {{"moonraker.conf", "[include moonraker.conf]\n" + server}},
         ""},
        {"no file defines it",
         {{"moonraker.conf", server + "[include mainsail.conf]\n"},
          {"mainsail.conf", "[update_manager mainsail]\n"}},
         ""},
        {"only an unincluded file", {{"moonraker.conf", server}, {"mainsail.conf", stanza}}, ""},
        {"a commented-out include",
         {{"moonraker.conf", server + "#[include mainsail.conf]\n"}, {"mainsail.conf", stanza}},
         ""},
        {"no root file", {{"mainsail.conf", stanza}}, ""},
        {"a later include overrides",
         {{"moonraker.conf", stanza + "[include mainsail.conf]\n"}, {"mainsail.conf", stanza}},
         "mainsail.conf"},
        {"a later stanza overrides the included one",
         {{"moonraker.conf", "[include mainsail.conf]\n" + stanza}, {"mainsail.conf", stanza}},
         "moonraker.conf"},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(MoonrakerConfigManager::find_section_file(
                  r.files, "moonraker.conf", "update_manager helixscreen") == r.expected);
    }
}
