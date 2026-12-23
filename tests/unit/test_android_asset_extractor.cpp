// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "android_asset_extractor.h"
#include "core/file_io.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;

// The extraction-gate policy is internal to android_asset_extractor.cpp, outside its
// __ANDROID__ block so it can be tested; declared by hand to keep the header the API.
namespace helix {
std::string trim_build_stamp(std::string stamp);
std::string resolve_asset_build_stamp(const std::string& apk_stamp,
                                      const std::string& fallback_version);
bool asset_extraction_can_skip(const std::string& resolved_stamp, const std::string& disk_stamp);
bool asset_extraction_succeeded(int dirs_requested, int dirs_extracted, int file_failures);
bool is_non_shippable_config_file(const std::string& filename);
bool asset_dir_is_user_layer(const std::string& asset_path);
int remove_compiled_font_sources(const std::string& fonts_dir);
void remove_extracted_translations(const std::string& target_dir);
} // namespace helix

// RAII temp directory helper

namespace {
class TempDir {
  public:
    TempDir(const std::string& prefix) {
        path_ = fs::temp_directory_path() / (prefix + "_" + helix::test::unique_suffix());
        fs::create_directories(path_);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    // Non-copyable
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const fs::path& path() const {
        return path_;
    }
    std::string str() const {
        return path_.string();
    }

  private:
    fs::path path_;
};
} // namespace

// Helper to write a file with content
static void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::trunc);
    ofs << content;
}

// Extraction Tests

TEST_CASE("A fresh install extracts the nested tree and writes the VERSION marker",
          "[android][asset]") {
    TempDir source("asset_src");
    TempDir parent("asset_parent");
    const fs::path target = parent.path() / "nested" / "target";

    write_file(source.path() / "a" / "b" / "c.txt", "deep");
    write_file(source.path() / "a" / "sibling.txt", "side");
    write_file(source.path() / "top.txt", "top");
    // A file left without a VERSION marker is stale.
    write_file(target / "top.txt", "stale");

    REQUIRE(extract_assets_if_needed(source.str(), target.string(), "3.14.159") ==
            AssetExtractionResult::EXTRACTED);
    auto line = [&](const fs::path& p) {
        return helix::text_io::read_first_line(target / p).value_or("");
    };
    CHECK(line("a/b/c.txt") == "deep");
    CHECK(line("a/sibling.txt") == "side");
    CHECK(line("top.txt") == "top");
    CHECK(line("VERSION") == "3.14.159");
}

TEST_CASE("Skips extraction if VERSION marker matches current version", "[android][asset]") {
    TempDir source("asset_src");
    TempDir target("asset_tgt");

    // Create source files
    write_file(source.path() / "data.txt", "original");

    // Pre-populate target with matching version
    write_file(target.path() / "VERSION", "2.0.0");
    write_file(target.path() / "data.txt", "old content");

    auto result = extract_assets_if_needed(source.str(), target.str(), "2.0.0");

    REQUIRE(result == AssetExtractionResult::ALREADY_CURRENT);
    // Target content should be unchanged (old content, not re-extracted)
    REQUIRE(helix::text_io::read_first_line(target.path() / "data.txt").value_or("") ==
            "old content");
}

TEST_CASE("Re-extracts if VERSION marker differs", "[android][asset]") {
    TempDir source("asset_src");
    TempDir target("asset_tgt");

    // Create source files with new content
    write_file(source.path() / "data.txt", "new content");

    // Pre-populate target with old version
    write_file(target.path() / "VERSION", "1.0.0");
    write_file(target.path() / "data.txt", "old content");

    auto result = extract_assets_if_needed(source.str(), target.str(), "2.0.0");

    REQUIRE(result == AssetExtractionResult::EXTRACTED);
    REQUIRE(helix::text_io::read_first_line(target.path() / "data.txt").value_or("") ==
            "new content");
    REQUIRE(helix::text_io::read_first_line(target.path() / "VERSION").value_or("") == "2.0.0");
}

TEST_CASE("Returns FAILED when source directory does not exist", "[android][asset]") {
    TempDir target("asset_tgt");

    auto result = extract_assets_if_needed("/nonexistent/source/dir", target.str(), "1.0.0");

    REQUIRE(result == AssetExtractionResult::FAILED);
}

// BUILD_STAMP gate — the APK extraction path's skip/retry policy

TEST_CASE("The build stamp resolves, and only a known matching stamp skips extraction",
          "[android][asset][stamp]") {
    struct Stamp {
        const char* apk;
        const char* version;
        const char* resolved;
    };
    // An empty stamp can never match the disk, so the release version stands in for it.
    const Stamp stamps[] = {
        {"1754923312345\n", "0.99.105", "1754923312345"},
        {"1754923312345\r\n", "0.99.105", "1754923312345"},
        {"1754923312345 ", "0.99.105", "1754923312345"},
        // Leading whitespace survives, so a different stamp never matches a trimmed one.
        {" 123", "0.99.105", " 123"},
        {"", "0.99.105", "version:0.99.105"},
        {"  \r\n", "0.99.105\n", "version:0.99.105"},
    };
    for (const Stamp& t : stamps) {
        CAPTURE(t.apk, t.version);
        CHECK(resolve_asset_build_stamp(t.apk, t.version) == t.resolved);
    }
    CHECK(trim_build_stamp("\n\n") == "");

    struct Skip {
        const char* resolved;
        const char* disk;
        bool skip;
    };
    const Skip skips[] = {
        {"version:0.99.105", "", false}, // first launch
        {"version:0.99.105", "version:0.99.105", true},
        {"version:0.99.106", "version:0.99.105", false},
        {"version:0.99.105", "1754923312345", false},
        {"1754923312345", "1754923312345", true},
        {"1754923312345", "1754923300000", false},
        {"", "", false}, // knowing nothing is no reason to skip
    };
    for (const Skip& k : skips) {
        CAPTURE(k.resolved, k.disk);
        CHECK(asset_extraction_can_skip(k.resolved, k.disk) == k.skip);
    }
}

TEST_CASE("Only a complete extraction records its stamp", "[android][asset][stamp]") {
    struct Row {
        int requested, extracted, failures;
        bool ok;
    };
    // A stamp recorded after ENOSPC pins every later launch to a truncated tree.
    const Row rows[] = {
        {12, 12, 0, true}, {12, 12, 1, false}, {12, 11, 0, false},
        {12, 8, 4, false}, {0, 0, 0, false},
    };
    for (const Row& r : rows) {
        CAPTURE(r.requested, r.extracted, r.failures);
        CHECK(asset_extraction_succeeded(r.requested, r.extracted, r.failures) == r.ok);
    }
}

// config/ shipping policy — nothing user-owned leaves the package

TEST_CASE("User files and runtime artifacts never ship; config seeds do",
          "[android][asset][config]") {
    // A packaged settings.json would put the packager's moonraker_host on every install.
    for (const char* name :
         {"settings.json", "settings-test.json", "helixconfig.json", "helixconfig-test.json",
          "helixconfig.json.voronv2", "crash.txt", "crash_1.txt", "crash_history.json",
          ".crash_restart_count", "tool_spools.json", "user_filaments.json",
          "filament_slot_overrides.json", "telemetry_device.json", "telemetry_queue.json",
          ".helix-screen.lock", "pending_remap.json"}) {
        CAPTURE(name);
        CHECK(is_non_shippable_config_file(name));
    }
    for (const char* name :
         {"settings.json.template", "helixscreen.env", "helixscreen.service", "helixscreen.init",
          "helixscreen-update.service", "99-helixscreen-backlight.rules",
          "refresh-service-units.sh", "printer_database.json", "printing_tips.json",
          "default_layout.json"}) {
        CAPTURE(name);
        CHECK_FALSE(is_non_shippable_config_file(name));
    }
}

TEST_CASE("config/ is the user layer; shipped trees are rewritten on update",
          "[android][asset][config]") {
    for (const char* dir : {"config", "config/themes", "config/printer_database.d"}) {
        CAPTURE(dir);
        CHECK(asset_dir_is_user_layer(dir));
    }
    // The read-only seeds find_readable() falls back to live under assets/config/.
    for (const char* dir :
         {"assets/config", "assets/config/themes/defaults", "ui_xml", "configs", ""}) {
        CAPTURE(dir);
        CHECK_FALSE(asset_dir_is_user_layer(dir));
    }
}

// App-private storage layout

static bool is_under(const std::string& path, const std::string& dir) {
    return path == dir || path.rfind(dir + "/", 0) == 0;
}

TEST_CASE("The storage layout keeps backups in app storage, outside the extracted tree",
          "[android][asset][backup]") {
    const std::string files = "/data/data/org.helixscreen.app/files";
    // A trailing slash on the files dir does not leak into the paths.
    const AndroidStorageLayout layout = android_storage_layout(files + "/");
    CHECK(layout.data_dir == files + "/data");
    CHECK(layout.backup_dir == files + "/state");
    CHECK(layout.backup_fallback_dir == files + "/.helixscreen");
    // An extraction prunes under data_dir, so a backup there would not survive an update.
    CHECK_FALSE(is_under(layout.backup_dir, layout.data_dir));
    CHECK_FALSE(is_under(layout.backup_fallback_dir, layout.data_dir));
}

// Auto Backup rules cover exactly the user's state in that layout

namespace {
using Rule = std::pair<std::string, std::string>; // {"include"|"exclude", path}

/// Every <include>/<exclude> under @p section (the whole file when empty).
std::set<Rule> backup_rules(const std::string& xml_path, const std::string& section = "") {
    const std::string xml = helix::text_io::read_file(xml_path).value_or("");
    REQUIRE_FALSE(xml.empty());
    size_t begin = 0;
    size_t end = xml.size();
    if (!section.empty()) {
        begin = xml.find("<" + section + ">");
        REQUIRE(begin != std::string::npos);
        end = xml.find("</" + section + ">", begin);
        REQUIRE(end != std::string::npos);
    }
    std::set<Rule> rules;
    for (const char* kind : {"include", "exclude"}) {
        const std::string open = std::string("<") + kind + " domain=\"file\" path=\"";
        for (size_t at = xml.find(open, begin); at != std::string::npos && at < end;
             at = xml.find(open, at + 1)) {
            const size_t path_start = at + open.size();
            rules.insert({kind, xml.substr(path_start, xml.find('"', path_start) - path_start)});
        }
    }
    return rules;
}

std::set<std::string> paths_of(const std::set<Rule>& rules, const std::string& kind) {
    std::set<std::string> out;
    for (const Rule& r : rules) {
        if (r.first == kind)
            out.insert(r.second);
    }
    return out;
}
} // namespace

TEST_CASE("Auto Backup includes the config layer and the settings backups",
          "[android][asset][backup]") {
    const std::string files = "/files";
    const AndroidStorageLayout layout = android_storage_layout(files);
    const auto relative = [&](const std::string& p) { return p.substr(files.size() + 1) + "/"; };
    const std::set<std::string> expected = {relative(layout.data_dir + "/config"),
                                            relative(layout.backup_dir)};

    const std::string res = "android/app/src/main/res/xml/";
    const std::set<Rule> legacy = backup_rules(res + "backup_rules.xml");
    CHECK(paths_of(legacy, "include") == expected);
    // Every exclusion narrows an include; one outside them would exclude nothing.
    for (const std::string& ex : paths_of(legacy, "exclude")) {
        CAPTURE(ex);
        CHECK(ex.rfind(relative(layout.data_dir + "/config"), 0) == 0);
    }
    CHECK(paths_of(legacy, "exclude").count("data/config/telemetry_device.json") == 1);
    CHECK(paths_of(legacy, "exclude").count("data/config/.helix-screen.lock") == 1);
    // A restored record would replay a stale tool map onto a reinstalled device.
    CHECK(paths_of(legacy, "exclude").count("data/config/pending_remap.json") == 1);
    // FileConfigStorage::preserve_corrupt() keeps a broken document as <config>.corrupt;
    // restoring one onto another device brings back nothing usable.
    CHECK(paths_of(legacy, "exclude").count("data/config/settings.json.corrupt") == 1);
    CHECK(paths_of(legacy, "exclude").count("data/config/settings-test.json.corrupt") == 1);

    // Android 12+ reads the other file; both of its sections must say the same.
    for (const char* section : {"cloud-backup", "device-transfer"}) {
        CAPTURE(section);
        CHECK(backup_rules(res + "data_extraction_rules.xml", section) == legacy);
    }
}

// Font C sources left by an earlier install are reclaimed

TEST_CASE("Only font C sources are removed from an extracted fonts dir",
          "[android][asset][fonts]") {
    TempDir tmp("fonts_reclaim");
    const fs::path fonts = tmp.path() / "fonts";
    write_file(fonts / "noto_sans_16.c", "static const uint8_t glyphs[] = {0};");
    write_file(fonts / "mdi_icons_32.c", "x");
    write_file(fonts / "NotoSans-Regular.ttf", "ttf");
    write_file(fonts / "cjk" / "noto_sans_cjk_16.bin", "bin");
    write_file(fonts / "custom_icons" / "spoolman.svg", "svg");

    CHECK(remove_compiled_font_sources(fonts.string()) == 2);
    CHECK_FALSE(fs::exists(fonts / "noto_sans_16.c"));
    CHECK_FALSE(fs::exists(fonts / "mdi_icons_32.c"));
    // CjkFontManager reads the .bin faces at runtime; nothing else here goes.
    CHECK(fs::exists(fonts / "cjk" / "noto_sans_cjk_16.bin"));
    CHECK(fs::exists(fonts / "NotoSans-Regular.ttf"));
    CHECK(fs::exists(fonts / "custom_icons" / "spoolman.svg"));
}

TEST_CASE("Extracted translations are cleared before the APK's packs refill them",
          "[android][asset][translation]") {
    TempDir tmp("translations_reclaim");
    const fs::path ui_xml = tmp.path() / "ui_xml";
    write_file(ui_xml / "translations" / "de.xml", "<translations/>");
    write_file(ui_xml / "translations" / "_keys.de.hxtr", "stale own key table");
    write_file(ui_xml / "translations" / "de.hxtr", "values");
    write_file(ui_xml / "home_panel.xml", "<component/>");

    remove_extracted_translations(tmp.path().string());
    CHECK_FALSE(fs::exists(ui_xml / "translations"));
    CHECK(fs::exists(ui_xml / "home_panel.xml"));
}
