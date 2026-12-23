// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "app_constants.h"
#include "config.h"
#include "config_testing.h"
#include "core/file_io.h"
#include "runtime_config.h"
#include "test_helpers/unique_temp_dir.h"
#include "wizard_config_paths.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Test fixture for Config class testing
// Accesses Config internals via ConfigTestAccess
namespace helix {
class ConfigTestFixture {
  protected:
    Config config;

    // Helper methods to access protected members
    void set_data_null(const std::string& json_ptr) {
        ConfigTestAccess::data(config)[json::json_pointer(json_ptr)] = nullptr;
    }

    void set_data_empty() {
        ConfigTestAccess::data(config) = {};
    }

    // Helper for plural naming refactor tests
    void set_data_for_plural_test(const json& data) {
        ConfigTestAccess::data(config) = data;
    }

    // Helper to get mutable reference to config data for migration testing
    json& get_data() {
        return ConfigTestAccess::data(config);
    }

    // Helper to check if config data contains a key
    bool data_contains(const std::string& key) {
        return ConfigTestAccess::data(config).contains(key);
    }

    // Helper to set config file path for save tests
    void set_path(const std::string& p) {
        ConfigTestAccess::path(config) = p;
    }

    // Run the real display migration Config::init() runs (migrate_display_config()
    // followed by the /display/ -> /input/ key moves), through the config_testing
    // seam, so these cases go red when production changes.
    void apply_migration() {
        helix::config_testing::run_display_migrations_for_test(ConfigTestAccess::data(config));
    }

    // Second migration step alone (/display/calibration + /display/touch_device ->
    // /input/). Production has no standalone entry point for it — init() always
    // runs it behind the same call as the display_* migration, and that migration
    // is a no-op on a config with no root-level display_* keys, so calling the
    // shared seam here is exactly what a real startup would do.
    void migrate_to_input() {
        helix::config_testing::run_display_migrations_for_test(ConfigTestAccess::data(config));
    }

    // Helper to check display subsection contains a key
    bool display_contains(const std::string& key) {
        return ConfigTestAccess::data(config).contains("display") &&
               ConfigTestAccess::data(config)["display"].contains(key);
    }

    // Helper to check calibration subsection contains a key (now under /input/)
    bool calibration_contains(const std::string& key) {
        return ConfigTestAccess::data(config).contains("input") &&
               ConfigTestAccess::data(config)["input"].contains("calibration") &&
               ConfigTestAccess::data(config)["input"]["calibration"].contains(key);
    }

    // Helper to get display section size
    size_t display_size() {
        return ConfigTestAccess::data(config).contains("display")
                   ? ConfigTestAccess::data(config)["display"].size()
                   : 0;
    }

    void setup_default_config() {
        // Manually populate ConfigTestAccess::data(config) with realistic test JSON (v3 format)
        ConfigTestAccess::data(config) = {
            {"config_version", 3},
            {"active_printer_id", "default"},
            {"printers",
             {{"default",
               {{"moonraker_host", "192.168.1.100"},
                {"moonraker_port", 7125},
                {"log_level", "debug"},
                {"heaters", {{"bed", "heater_bed"}, {"hotend", "extruder"}}},
                {"temp_sensors", {{"bed", "temperature_sensor bed"}, {"hotend", "extruder"}}},
                {"fans", {{"hotend", "heater_fan hotend_fan"}, {"part", "fan"}}},
                {"hardware_map", {{"heated_bed", "heater_bed"}, {"hotend", "extruder"}}}}}}}};
        ConfigTestAccess::active_printer_id(config) = "default";
    }

    void setup_minimal_config() {
        // Minimal config for wizard testing (default host, v3 format)
        ConfigTestAccess::data(config) = {
            {"config_version", 3},
            {"active_printer_id", "default"},
            {"printers",
             {{"default", {{"moonraker_host", "127.0.0.1"}, {"moonraker_port", 7125}}}}}};
        ConfigTestAccess::active_printer_id(config) = "default";
    }

    void setup_incomplete_config() {
        // Config missing hardware_map (should trigger wizard, v3 format)
        ConfigTestAccess::data(config) = {
            {"config_version", 3},
            {"active_printer_id", "default"},
            {"printers",
             {{"default", {{"moonraker_host", "192.168.1.50"}, {"moonraker_port", 7125}}}}}};
        ConfigTestAccess::active_printer_id(config) = "default";
    }
};
} // namespace helix

// get(): reads existing values, throws on missing or mistyped keys

TEST_CASE_METHOD(ConfigTestFixture, "Config: get() with missing key throws exception",
                 "[core][config][get]") {
    setup_default_config();

    // out_of_range, not type_error: get() uses at() so a missing key never
    // vivifies a null on the way to failing (#1129).
    for (const char* key : {"nonexistent_key", "hardware_map/missing"}) {
        INFO("key: " << key);
        REQUIRE_THROWS_AS(config.get<std::string>(config.df() + key),
                          nlohmann::detail::out_of_range);
        REQUIRE_FALSE(config.exists(config.df() + key));
    }
}

// get() with a default: the stored value wins, the default fills any gap

TEST_CASE_METHOD(ConfigTestFixture, "Config: get() with default returns value or default",
                 "[core][config][get][default]") {
    struct Row {
        const char* name;
        bool empty_document;
        const char* path; // under df() unless it starts with '/'
        const char* expected;
    };
    const Row rows[] = {
        {"present", false, "moonraker_host", "192.168.1.100"},
        {"missing", false, "printer_name", "fallback"},
        {"empty document", true, "moonraker_host", "fallback"},
        {"wrong depth", false, "/nonexistent/path/key", "fallback"},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        if (r.empty_document) {
            set_data_empty();
        } else {
            setup_default_config();
        }
        const std::string path = r.path[0] == '/' ? r.path : config.df() + r.path;
        CHECK(config.get<std::string>(path, "fallback") == r.expected);
    }
    setup_default_config();
    CHECK(config.get<int>(config.df() + "moonraker_port", 9999) == 7125);
}

// set() operations

TEST_CASE_METHOD(ConfigTestFixture, "Config: set() creates and updates keys at any depth",
                 "[config][set]") {
    setup_default_config();
    const std::string df = config.df();

    struct Row {
        std::string path;
        const char* value;
    };
    const Row rows[] = {
        {"/new_key", "new_value"},                    // new top-level key
        {df + "moonraker_host", "10.0.0.1"},          // existing key
        {df + "hardware_map/main_led", "neopixel"},   // new nested key
        {df + "hardware_map/hotend", "extruder1"},    // existing nested key
        {df + "nested/level1/level2/level3", "deep"}, // several missing parents
    };
    for (const Row& r : rows) {
        INFO("path: " << r.path);
        config.set<std::string>(r.path, r.value);
        CHECK(config.get<std::string>(r.path) == r.value);
    }
}

// is_wizard_required(): only a boolean true wizard_completed skips the wizard

TEST_CASE_METHOD(ConfigTestFixture, "Config: is_wizard_required prefers the per-printer flag",
                 "[config][wizard]") {
    struct Row {
        const char* name;
        json root_flag;
        json printer_flag; // discarded: the key is absent
        bool expected;
    };
    const json absent = json::parse("", nullptr, false);
    const Row rows[] = {
        {"a per-printer true beats a root false", false, true, false},
        {"the root true stands in for a missing per-printer flag", true, absent, false},
        {"false runs", false, absent, true},
        {"missing runs", absent, absent, true},
        {"a string \"true\" is not a boolean, runs", "true", absent, true},
        {"null runs", nullptr, absent, true},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        json doc = {{"active_printer_id", "voron"},
                    {"printers", {{"voron", {{"moonraker_host", "10.0.0.1"}}}}}};
        if (!r.root_flag.is_discarded()) {
            doc["wizard_completed"] = r.root_flag;
        }
        if (!r.printer_flag.is_discarded()) {
            doc["printers"]["voron"]["wizard_completed"] = r.printer_flag;
        }
        set_data_for_plural_test(doc);
        config.set_active_printer("voron");
        CHECK(config.is_wizard_required() == r.expected);
    }
}

// Wizard Config Path Constants Tests - Verify suffix format (v3 multi-printer)
// Constants are now suffixes — callers prepend config->df() for full path.

// Display Config Migration Tests - Phase 1 of display config refactoring

TEST_CASE_METHOD(ConfigTestFixture, "Config: migrates /display/calibration to /input/calibration",
                 "[config][input][migration]") {
    const json calibration = {{"valid", false}, {"a", 1.0}, {"b", 0.0}, {"c", 0.0},
                              {"d", 0.0},       {"e", 1.0}, {"f", 0.0}};
    set_data_for_plural_test({{"display", {{"calibration", calibration}}}});

    migrate_to_input();

    REQUIRE(config.get<json>("/input/calibration") == calibration);
    REQUIRE_FALSE(display_contains("calibration"));
}

// Display Config Migration Tests - Comprehensive coverage

// Migration Detection Tests

// Individual Key Migration Tests

TEST_CASE_METHOD(ConfigTestFixture, "Config: migration removes all old root-level display keys",
                 "[config][display][migration]") {
    // Full old format config with all legacy keys
    json old_format = {{"display_rotate", 90},
                       {"display_sleep_sec", 900},
                       {"display_dim_sec", 180},
                       {"display_dim_brightness", 25},
                       {"touch_calibrated", true},
                       {"touch_calibration",
                        {{"a", 1.1}, {"b", 0.0}, {"c", 5.0}, {"d", 0.0}, {"e", 0.9}, {"f", 10.0}}},
                       {"printer", {{"moonraker_host", "test"}}}};

    set_data_for_plural_test(old_format);
    apply_migration();

    // All old keys should be gone
    REQUIRE_FALSE(data_contains("display_rotate"));
    REQUIRE_FALSE(data_contains("display_sleep_sec"));
    REQUIRE_FALSE(data_contains("display_dim_sec"));
    REQUIRE_FALSE(data_contains("display_dim_brightness"));
    REQUIRE_FALSE(data_contains("touch_calibrated"));
    REQUIRE_FALSE(data_contains("touch_calibration"));

    // All values should be in new location
    REQUIRE(config.get<int>("/display/rotate") == 90);
    REQUIRE(config.get<int>("/display/sleep_sec") == 900);
    REQUIRE(config.get<int>("/display/dim_sec") == 180);
    REQUIRE(config.get<int>("/display/dim_brightness") == 25);
    REQUIRE(config.get<bool>("/input/calibration/valid") == true);
    REQUIRE(config.get<double>("/input/calibration/a") == Catch::Approx(1.1));
}

// Default values: read through the two public paths that build them, each read
// with a fallback no default equals (kAbsentSentinel) so an absent or wrong key
// fails instead of echoing. House style: tests/unit/test_config_migrations.cpp.

namespace {

/// Fallback for the default-value reads below. No production default equals it,
/// so getting it back means the key was missing rather than matching.
const json kAbsentSentinel = "<<key absent>>";

struct ConfigDefault {
    const char* pointer;
    json expected;
};

/// The defaults get_default_config() builds, keyed by JSON pointer.
/// /display/* comes from get_default_display_config() (src/settings/config.cpp:90);
/// /input/* from the literal in get_default_config() (src/settings/config.cpp:1364)
/// and the ensure-block that mirrors it (src/settings/config.cpp:1886).
/// Deliberately absent: /display/rotate — see the rotate case below.
const std::vector<ConfigDefault>& expected_defaults() {
    static const std::vector<ConfigDefault> table = {
        {"/display/sleep_sec", 3600},
        {"/display/dim_sec", 600},
        {"/display/dim_brightness", 30},
        {"/display/drm_device", ""},
        {"/display/gcode_render_mode", 0},
        {"/display/bed_mesh_render_mode", 0},
        {"/display/gpu_3d_blocked", false},
        {"/display/gpu_blur_blocked", false},
        {"/input/touch_device", ""},
        {"/input/scroll_throw", 25},
        {"/input/scroll_limit", 10},
        {"/input/long_press_time", 500},
        {"/input/calibration/valid", false},
        // Identity matrix: a=1, b=0, c=0, d=0, e=1, f=0
        {"/input/calibration/a", 1.0},
        {"/input/calibration/b", 0.0},
        {"/input/calibration/c", 0.0},
        {"/input/calibration/d", 0.0},
        {"/input/calibration/e", 1.0},
        {"/input/calibration/f", 0.0},
    };
    return table;
}

/// Builds a config the way first boot does: an empty sandbox directory with no
/// settings.json, so Config::init() takes the "Create default config" branch
/// (src/settings/config.cpp:1766) and then runs the ensure-defaults blocks
/// (src/settings/config.cpp:1872, :1886). HELIX_CONFIG_DIR keeps the
/// backup-restore search paths inside the temp dir so the host config cannot
/// leak in and supply the values under test.
class FreshConfigFixture {
  protected:
    Config config;

    FreshConfigFixture() {
        temp_dir_ = helix::test::unique_temp_dir("helix_fresh_config_test");
        std::filesystem::remove_all(temp_dir_);
        std::filesystem::create_directories(temp_dir_);

        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        setenv("HELIX_CONFIG_DIR", temp_dir_.c_str(), 1);

        config.init((std::filesystem::path(temp_dir_) / "settings.json").string());
    }

    ~FreshConfigFixture() {
        if (had_config_dir_) {
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_CONFIG_DIR");
        }
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

  private:
    std::string temp_dir_;
    std::string saved_config_dir_;
    bool had_config_dir_ = false;
};

} // namespace

TEST_CASE_METHOD(FreshConfigFixture, "Config: a first-boot config carries the shipped defaults",
                 "[config][display][defaults]") {
    // Reached through Config::init() on an empty directory, so this also covers
    // the ensure-defaults blocks that run after the default document is built.
    for (const auto& d : expected_defaults()) {
        INFO("pointer: " << d.pointer << " expected: " << d.expected.dump());
        REQUIRE(config.get<json>(d.pointer, kAbsentSentinel) == d.expected);
    }
    // Absent on purpose: a missing rotation means "never chosen", so the kernel
    // orientation applies, and a missing log level lets test mode pick DEBUG.
    REQUIRE_FALSE(config.exists("/display/rotate"));
    REQUIRE_FALSE(config.exists("/log_level"));
}

// Edge Cases

TEST_CASE_METHOD(
    ConfigTestFixture,
    "Config: migration does not overwrite existing /display/ values with old root values",
    "[config][display][migration]") {
    // Set up config with both old and new format - new should win
    json mixed = {{"display_rotate", 90},     // Old value
                  {"display_sleep_sec", 300}, // Old value
                  {"display",
                   {
                       {"rotate", 180},   // New value should NOT be overwritten
                       {"sleep_sec", 600} // New value should NOT be overwritten
                   }}};
    set_data_for_plural_test(mixed);
    apply_migration();

    // Verify new values were preserved
    REQUIRE(get_data()["display"]["rotate"] == 180);
    REQUIRE(get_data()["display"]["sleep_sec"] == 600);

    // Verify old keys were removed
    REQUIRE_FALSE(data_contains("display_rotate"));
    REQUIRE_FALSE(data_contains("display_sleep_sec"));
}

// Log Level Integration Test (using real Config::init())
// This test calls the REAL Config::init() function with a temp file to verify
// the actual default config behavior.

// LANGUAGE CONFIG TESTS

// Config Versioning & Migration Tests

/// RAII: redirect HOME and BOTH backup tiers (primary StateDirectory + $HOME
/// fallback) into a temp dir, so a real backup on this machine cannot influence
/// the test, and the test cannot touch the real one.
struct BackupSandbox {
    std::filesystem::path dir;
    std::string prev_state_dir;
    std::string prev_fallback_dir;
    std::string original_home;
    bool had_home;

    explicit BackupSandbox(const std::string& name = "nobackup")
        : dir(helix::test::unique_temp_dir("helix_test_" + name)),
          prev_state_dir(app_constants::update::detail::state_dir_ref()),
          prev_fallback_dir(app_constants::update::detail::backup_fallback_dir_ref()),
          had_home(std::getenv("HOME") != nullptr) {
        if (had_home)
            original_home = std::getenv("HOME");
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        setenv("HOME", dir.string().c_str(), 1);
        app_constants::update::detail::state_dir_ref() = (dir / "var-lib").string();
        app_constants::update::detail::backup_fallback_dir_ref() = (dir / ".helixscreen").string();
    }

    ~BackupSandbox() {
        if (had_home)
            setenv("HOME", original_home.c_str(), 1);
        else
            unsetenv("HOME");
        // The saved values, never recomputed ones: the test sandbox points these
        // at a temp dir, and recomputing would aim later tests at a real backup.
        app_constants::update::detail::state_dir_ref() = prev_state_dir;
        app_constants::update::detail::backup_fallback_dir_ref() = prev_fallback_dir;
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::string config_path() const {
        return (dir / "settings-test.json").string();
    }

    /// Write a backup at the primary (StateDirectory) tier.
    void write_primary_backup(const json& j) {
        std::filesystem::create_directories(app_constants::update::state_dir());
        std::ofstream o(app_constants::update::config_backup_primary());
        o << j.dump(2);
    }

    bool primary_backup_exists() const {
        return std::filesystem::exists(app_constants::update::config_backup_primary());
    }

    json read_primary_backup() const {
        return json::parse(std::fstream(app_constants::update::config_backup_primary()));
    }
};

/// A settings document written into its own temp directory, removed on scope exit.
struct SettingsFile {
    std::string dir;
    std::string path;

    SettingsFile(const char* tag, const json& doc)
        : dir(helix::test::unique_temp_dir(tag)), path(dir + "/test_config.json") {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::ofstream(path) << doc.dump(2);
    }
    ~SettingsFile() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

TEST_CASE_METHOD(
    ConfigTestFixture,
    "Config: a config below the migration floor is kept aside and replaced by defaults",
    "[core][config][migration][versioning]") {
    json v5_config = {{"config_version", 5},
                      {"brightness", 50},
                      {"active_printer_id", "ender3"},
                      {"printers", {{"ender3", {{"moonraker_host", "192.168.1.100"}}}}}};
    SettingsFile file("helix_floor_test", v5_config);

    BackupSandbox guard;
    helix::LogCapture log;
    Config test_config;
    test_config.init(file.path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE(test_config.get_active_printer_id() == "default");
    REQUIRE(test_config.get<std::string>(test_config.df() + "moonraker_host") == "192.168.1.100");
    REQUIRE_FALSE(test_config.exists("/printers/ender3"));
    REQUIRE(log.count_containing("config_version 5") == 1);

    auto kept = json::parse(std::ifstream(file.path + ".pre-migration"));
    REQUIRE(kept == v5_config);
}

TEST_CASE_METHOD(ConfigTestFixture, "Config: a config at the migration floor is migrated",
                 "[core][config][migration][versioning]") {
    json v9_config = {{"config_version", kMinMigratableConfigVersion},
                      {"active_printer_id", "ender3"},
                      {"printers", {{"ender3", {{"moonraker_host", "192.168.1.100"}}}}}};
    SettingsFile file("helix_floor_v9_test", v9_config);

    BackupSandbox guard;
    Config test_config;
    test_config.init(file.path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE(test_config.get_active_printer_id() == "ender3");
    REQUIRE(test_config.get<std::string>(test_config.df() + "moonraker_host") == "192.168.1.100");
}

TEST_CASE_METHOD(ConfigTestFixture, "Config: factory reset removes rolling backups at every tier",
                 "[config][reset][1714]") {
    const std::string old_host = "192.168.168.7";
    std::string temp_dir = helix::test::unique_temp_dir("helix_reset_backups");
    std::filesystem::create_directories(temp_dir);
    std::string temp_path = temp_dir + "/settings.json";

    // Redirects both backup tiers (and HOME) into guard.dir
    BackupSandbox guard;

    json old_config = {
        {"config_version", kCurrentConfigVersion},
        {"wizard_completed", true},
        {"printers", {{"default", {{"moonraker_host", old_host}, {"moonraker_port", 7125}}}}}};
    {
        std::ofstream o(temp_path);
        o << old_config.dump(2);
    }

    const std::vector<std::string> config_tiers = {
        app_constants::update::config_backup_primary(),
        app_constants::update::config_backup_fallback(),
        app_constants::update::legacy_config_backup_primary(),
        app_constants::update::legacy_config_backup_fallback(),
    };
    const std::vector<std::string> env_tiers = {
        app_constants::update::env_backup_primary(),
        app_constants::update::env_backup_fallback(),
    };

    // Seed every tier the restore path reads, so the assertions below prove
    // removal rather than absence.
    for (const auto& tier : config_tiers) {
        std::filesystem::create_directories(std::filesystem::path(tier).parent_path());
        std::ofstream o(tier);
        o << old_config.dump(2);
    }
    for (const auto& tier : env_tiers) {
        std::filesystem::create_directories(std::filesystem::path(tier).parent_path());
        std::ofstream o(tier);
        o << "MOONRAKER_HOST=" << old_host << "\n";
    }
    for (const auto& tier : config_tiers)
        REQUIRE(std::filesystem::exists(tier));
    for (const auto& tier : env_tiers)
        REQUIRE(std::filesystem::exists(tier));

    Config config;
    config.init(temp_path);
    REQUIRE(config.get<std::string>(config.df() + "moonraker_host") == old_host);

    // The factory-reset path: reset, persist, then the settings file is gone
    config.reset_to_defaults();
    config.save();

    for (const auto& tier : config_tiers)
        REQUIRE_FALSE(std::filesystem::exists(tier));
    for (const auto& tier : env_tiers)
        REQUIRE_FALSE(std::filesystem::exists(tier));

    // With settings.json missing and no backups left, init() must land on
    // fresh defaults, not the pre-reset config.
    std::filesystem::remove(temp_path);
    Config after;
    after.init(temp_path);
    REQUIRE(after.is_wizard_required());
    REQUIRE(after.get<std::string>(after.df() + "moonraker_host", "") != old_host);
    for (const auto& tier : config_tiers)
        REQUIRE_FALSE(std::filesystem::exists(tier));

    std::filesystem::remove_all(temp_dir);
}

// Versionless (version 0) documents: the single /printer shape

TEST_CASE("Config: every shipped preset loads as a fresh install in the /printers shape",
          "[core][config][migration][preset]") {
    namespace fs = std::filesystem;
    std::string src = __FILE__;
    // __FILE__ is repo-relative or absolute; either way the prefix is the root.
    const std::string presets_dir =
        src.substr(0, src.rfind("tests/unit/")) + "assets/config/presets";

    int checked = 0;
    for (const auto& entry : fs::directory_iterator(presets_dir)) {
        if (entry.path().extension() != ".json") {
            continue;
        }
        const std::string name = entry.path().filename().string();
        INFO("preset " << name);
        const json preset = json::parse(std::ifstream(entry.path()));
        REQUIRE_FALSE(preset.contains("config_version"));
        const json& legacy_printer = preset.at("printer");

        std::string temp_dir = helix::test::unique_temp_dir("helix_preset_load");
        fs::create_directories(temp_dir);
        std::string temp_path = temp_dir + "/settings.json";
        fs::copy_file(entry.path(), temp_path);

        BackupSandbox guard;
        Config test_config;
        test_config.init(temp_path);
        const json doc = test_config.get<json>("", json());

        REQUIRE(doc.at("config_version") == kCurrentConfigVersion);
        REQUIRE_FALSE(doc.contains("printer"));

        std::string slug = "default";
        for (const char* key : {"printer_name", "name"}) {
            if (legacy_printer.contains(key)) {
                slug = Config::slugify(legacy_printer.at(key).get<std::string>());
                break;
            }
        }
        REQUIRE(test_config.get_active_printer_id() == slug);
        const json& printer = doc.at("printers").at(slug);

        if (legacy_printer.contains("heaters")) {
            CHECK(printer.at("heaters") == legacy_printer.at("heaters"));
        }
        if (preset.contains("preset")) {
            CHECK(printer.at("preset") == preset.at("preset"));
        }

        const json legacy_leds = legacy_printer.value("leds", json::object());
        const std::string strip = legacy_leds.value("strip", "");
        CHECK(printer.at("leds").at("selected") ==
              (strip.empty() ? json::array() : json::array({strip})));
        if (legacy_leds.contains("selected_strips")) {
            CHECK(printer.at("leds").at("selected_strips") == legacy_leds.at("selected_strips"));
        }

        json rotate;
        if (preset.contains("display") && preset.at("display").contains("rotate")) {
            rotate = preset.at("display").at("rotate");
        } else if (preset.contains("display_rotate")) {
            rotate = preset.at("display_rotate");
        }
        if (!rotate.is_null()) {
            CHECK(doc.at("display").at("rotate") == rotate);
        }
        CHECK_FALSE(doc.contains("display_rotate"));
        CHECK(doc.at("printers").at("show_printer_switcher") == false);

        CHECK(test_config.is_wizard_required() != preset.value("wizard_completed", false));

        fs::remove_all(temp_dir);
        ++checked;
    }
    REQUIRE(checked >= 20);
}

TEST_CASE("Config: version-0 migration restructures single printer to multi-printer",
          "[core][config][migration][v4]") {
    // A version-0 document in the single /printer shape the shipped presets use
    json v0_config = {
        {"dark_mode", true},
        {"wizard_completed", true},
        {"printer",
         {{"name", "My Voron 2.4"},
          {"moonraker_host", "192.168.1.112"},
          {"moonraker_port", 7125},
          {"moonraker_api_key", false},
          {"heaters", {{"bed", "heater_bed"}, {"hotend", "extruder"}}},
          {"leds", {{"strip", "neopixel"}}}}},
        {"display", {{"printer_image", "shipped:voron-v2"}, {"rotate", 0}}},
        {"filament", {{"extrude_speed", 10}}},
        {"panel_widgets", {{"home", json::array({{{"id", "temp"}, {"enabled", true}}})}}}};

    SettingsFile file("helix_test_v3_to_v4", v0_config);

    BackupSandbox guard;
    Config test_config;
    test_config.init(file.path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE_FALSE(test_config.get<json>("", json()).contains("printer"));
    // Keyed by the slugified name, which df() resolves to.
    REQUIRE(test_config.get_active_printer_id() == "my-voron-2-4");
    REQUIRE(test_config.get<std::string>(test_config.df() + "moonraker_host") == "192.168.1.112");
    REQUIRE(test_config.get<int>(test_config.df() + "moonraker_port") == 7125);
    REQUIRE(test_config.get<int>(test_config.df() + "filament/extrude_speed") == 10);

    // The widgets move under the printer, and the later v22 step lifts the flat
    // array into pages.
    auto pw = test_config.get<json>(test_config.df() + "panel_widgets/home", json());
    REQUIRE(pw.is_object());
    REQUIRE(pw["pages"].size() == 1);
    auto widgets = pw["pages"][0]["widgets"];
    REQUIRE(widgets.size() == 1);
    REQUIRE(widgets[0]["id"] == "temp");

    CHECK(test_config.get<json>(test_config.df() + "leds/selected", json()) ==
          json::array({"neopixel"}));
    REQUIRE(test_config.get<std::string>(test_config.df() + PRINTER_IMAGE) == "shipped:voron-v2");
    REQUIRE_FALSE(test_config.get<json>("/display", json::object()).contains("printer_image"));
    REQUIRE(test_config.get<int>("/display/rotate") == 0);

    // Copied to the printer entry; the root flag stays.
    REQUIRE(test_config.get<bool>(test_config.df() + "wizard_completed") == true);
    REQUIRE(test_config.get<bool>("/wizard_completed") == true);
}

TEST_CASE("Config: version-0 migration sets the printer switcher only for one printer",
          "[core][config][migration][v5]") {
    struct Row {
        const char* name;
        json printers;
        bool switcher_written; // written as false
    };
    const Row rows[] = {
        {"one printer",
         {{"ender3", {{"moonraker_host", "192.168.1.50"}, {"moonraker_port", 7125}}}},
         true},
        {"several printers",
         {{"ender3", {{"moonraker_host", "192.168.1.50"}}},
          {"voron", {{"moonraker_host", "192.168.1.51"}}}},
         false},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        SettingsFile file("helix_test_v4_to_v5",
                          {{"active_printer_id", "ender3"}, {"printers", r.printers}});
        BackupSandbox guard;
        Config test_config;
        test_config.init(file.path);

        REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
        CHECK(test_config.exists("/printers/show_printer_switcher") == r.switcher_written);
        CHECK_FALSE(test_config.get<bool>("/printers/show_printer_switcher", false));
    }
}

// v13 → v14: fold legacy telemetry_config.json into settings.json

TEST_CASE("Config: v13→v14 folds legacy telemetry_config.json into settings",
          "[core][config][migration][v14]") {
    struct Row {
        const char* name;
        json settings_value; // null = key absent from settings.json
        const char* legacy;
        bool expected;
    };
    const Row rows[] = {
        {"enabled legacy state is imported", nullptr, R"({"enabled": true})", true},
        {"disabled legacy state is imported", nullptr, R"({"enabled": false})", false},
        // settings.json is authoritative: the legacy file never overrides it
        {"an existing /telemetry_enabled wins", true, R"({"enabled": false})", true},
        {"no legacy file leaves the key unwritten", nullptr, nullptr, false},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            json v13 = {{"config_version", 13},
                        {"active_printer_id", "default"},
                        {"printers", {{"default", {{"moonraker_host", "127.0.0.1"}}}}}};
            if (!r.settings_value.is_null()) {
                v13["telemetry_enabled"] = r.settings_value;
            }
            SettingsFile file("helix_test_v13_to_v14", v13);
            const std::string legacy_path = file.dir + "/telemetry_config.json";
            if (r.legacy) {
                std::ofstream(legacy_path) << r.legacy;
            }

            Config test_config;
            test_config.init(file.path);

            REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
            if (!r.legacy) {
                CHECK_FALSE(test_config.exists("/telemetry_enabled"));
                continue;
            }
            REQUIRE(test_config.exists("/telemetry_enabled"));
            CHECK(test_config.get<bool>("/telemetry_enabled") == r.expected);
            // The legacy file is removed either way so it can never re-poison a startup.
            CHECK_FALSE(std::filesystem::exists(legacy_path));
        }
    }
}

// v22→v23: the Macro Button widget's per-instance run gate flipped polarity and
// name (skip_param_prompt -> require_confirmation). The rewrite must be lossless
// in both directions, must not invent a value for widgets that never carried the
// key, and must clear the legacy key so it cannot be read back later.
TEST_CASE("Config: v22→v23 rewrites macro widget skip_param_prompt",
          "[core][config][migration][v23]") {
    json v22_config = {{"config_version", 22},
                       {"active_printer_id", "default"},
                       {"printers",
                        {{"default",
                          {{"panel_widgets",
                            {{"home",
                              {{"pages",
                                {{{"id", "main"},
                                  {"widgets",
                                   {// legacy true -> confirmation off
                                    {{"id", "favorite_macro:1"},
                                     {"enabled", true},
                                     {"config", {{"macro", "PURGE"}, {"skip_param_prompt", true}}}},
                                    // legacy false -> confirmation on
                                    {{"id", "favorite_macro:2"},
                                     {"enabled", true},
                                     {"config", {{"macro", "G28"}, {"skip_param_prompt", false}}}},
                                    // never carried the key -> left alone
                                    {{"id", "favorite_macro:3"},
                                     {"enabled", true},
                                     {"config", {{"macro", "LOAD_FILAMENT"}}}},
                                    // an unrelated widget's config must not be touched
                                    {{"id", "camera"},
                                     {"enabled", true},
                                     {"config", {{"url", "rtsp://x"}}}}}}}}}}}}}}}}}};
    SettingsFile file("helix_test_v22_to_v23", v22_config);

    Config test_config;
    test_config.init(file.path);

    const std::string base = "/printers/default/panel_widgets/home/pages/0/widgets/";

    REQUIRE(test_config.get<bool>(base + "0/config/require_confirmation") == false);
    REQUIRE_FALSE(test_config.exists(base + "0/config/skip_param_prompt"));

    REQUIRE(test_config.get<bool>(base + "1/config/require_confirmation") == true);
    REQUIRE_FALSE(test_config.exists(base + "1/config/skip_param_prompt"));

    // No key before, no key after — the default lives in the struct, not the file.
    REQUIRE_FALSE(test_config.exists(base + "2/config/require_confirmation"));
    REQUIRE(test_config.get<std::string>(base + "2/config/macro") == "LOAD_FILAMENT");

    REQUIRE(test_config.get<std::string>(base + "3/config/url") == "rtsp://x");

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
}

// v14->v15: an AD5X still carrying the wizard-era display overrides
// (hardware_blank=0 AND sleep_backlight_off=false) is put back on its preset.
// Detection needs both stale values and an AD5X, found either by the top-level
// preset or by /printers/<id>/type. See FLASHFORGE_AD5X_SUPPORT.md.
TEST_CASE_METHOD(ConfigTestFixture, "Config: v14→v15 restores the AD5X sleep preset",
                 "[core][config][migration][versioning]") {
    const json stale = {
        {"hardware_blank", 0}, {"sleep_backlight_off", false}, {"backlight_enable_ioctl", false}};
    struct Row {
        const char* name;
        json doc;
        int hardware_blank;
        bool sleep_backlight_off;
    };
    const Row rows[] = {
        {"AD5X preset after a wizard override",
         {{"preset", "ad5x"}, {"display", stale}, {"printer", {{"moonraker_host", "127.0.0.1"}}}},
         1,
         true},
        {"AD5X found by printer type in a multi-printer config",
         {{"display", stale},
          {"printers",
           {{"my-ad5x", {{"type", "FlashForge Adventurer 5X"}, {"moonraker_host", "127.0.0.1"}}}}}},
         1,
         true},
        // The user's own workaround: only sleep_backlight_off was changed
        {"a version 12 config is repaired too",
         {{"config_version", 12},
          {"preset", "ad5x"},
          {"display", stale},
          {"printer", {{"moonraker_host", "127.0.0.1"}}}},
         1,
         true},
        {"one stale value alone is kept",
         {{"preset", "ad5x"},
          {"display", {{"hardware_blank", 1}, {"sleep_backlight_off", false}}},
          {"printer", {{"moonraker_host", "127.0.0.1"}}}},
         1,
         false},
        // CC1 legitimately ships these values
        {"a non-AD5X printer is left alone",
         {{"preset", "cc1"}, {"display", stale}, {"printer", {{"moonraker_host", "127.0.0.1"}}}},
         0,
         false},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            json doc = r.doc;
            if (!doc.contains("config_version")) {
                doc["config_version"] = 14;
            }
            SettingsFile file("helix_migration_v15", doc);
            BackupSandbox guard;
            Config test_config;
            test_config.init(file.path);

            REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
            CHECK(test_config.get<int>("/display/hardware_blank") == r.hardware_blank);
            CHECK(test_config.get<bool>("/display/sleep_backlight_off") == r.sleep_backlight_off);
        }
    }
}

// Multi-printer CRUD

TEST_CASE_METHOD(ConfigTestFixture, "Config: slugify converts names to URL-safe IDs",
                 "[core][config][multi-printer]") {
    REQUIRE(Config::slugify("Voron 2.4") == "voron-2-4");
    REQUIRE(Config::slugify("Ender 3 Pro") == "ender-3-pro");
    REQUIRE(Config::slugify("  --Leading Hyphens--  ") == "leading-hyphens");
    REQUIRE(Config::slugify("UPPERCASE") == "uppercase");
    REQUIRE(Config::slugify("special!@#chars") == "special-chars");
    REQUIRE(Config::slugify("") == "default");
    REQUIRE(Config::slugify("   ") == "default");
    REQUIRE(Config::slugify("simple") == "simple");
    REQUIRE(Config::slugify("a--b") == "a-b");
}

TEST_CASE_METHOD(ConfigTestFixture,
                 "Config: set_active_printer switches df() routing and refuses an unknown id",
                 "[core][config][multi-printer]") {
    set_data_for_plural_test({{"active_printer_id", "voron"},
                              {"printers",
                               {{"voron", {{"moonraker_host", "192.168.1.10"}}},
                                {"ender3", {{"moonraker_host", "192.168.1.20"}}}}}});
    REQUIRE(config.set_active_printer("voron"));
    REQUIRE(config.get<std::string>(config.df() + "moonraker_host") == "192.168.1.10");

    REQUIRE(config.set_active_printer("ender3"));
    REQUIRE(config.get<std::string>(config.df() + "moonraker_host") == "192.168.1.20");

    REQUIRE_FALSE(config.set_active_printer("nonexistent"));
    REQUIRE(config.get_active_printer_id() == "ender3");
}

// A printer added by address has no name or type until it connects and is identified.
TEST_CASE_METHOD(ConfigTestFixture,
                 "Config: a printer's display name is its name, then its type, then its host",
                 "[core][config][multi-printer]") {
    set_data_for_plural_test({{"active_printer_id", "voron"},
                              {"printers",
                               {{"voron", {{"printer_name", "Voron 2.4"}, {"type", "Voron"}}},
                                {"printer-2", {{"moonraker_host", "10.0.0.2"}}},
                                {"printer-3", {{"moonraker_host", "10.0.0.3"}, {"type", "AD5M"}}},
                                {"printer-4", nlohmann::json::object()}}}});
    CHECK(config.get_printer_display_name("voron", "-") == "Voron 2.4");
    CHECK(config.get_printer_display_name("printer-3", "-") == "AD5M");
    CHECK(config.get_printer_display_name("printer-2", "-") == "10.0.0.2");
    CHECK(config.get_printer_display_name("printer-4", "-") == "-");

    REQUIRE(config.set_active_printer("voron"));
    CHECK(config.get_active_printer_name() == "Voron 2.4");
    REQUIRE(config.set_active_printer("printer-2"));
    CHECK(config.get_active_printer_name() == "10.0.0.2");
    REQUIRE(config.set_active_printer("printer-4"));
    CHECK(config.get_active_printer_name() == "printer-4");
}

TEST_CASE_METHOD(ConfigTestFixture, "Config: find_printer_by_host matches host and port",
                 "[core][config][multi-printer]") {
    set_data_for_plural_test(
        {{"active_printer_id", "voron"},
         {"printers",
          {{"show_printer_switcher", true},
           {"voron", {{"moonraker_host", "192.168.1.10"}}},
           {"ender3", {{"moonraker_host", "192.168.1.20"}, {"moonraker_port", 7126}}}}}});

    CHECK(config.find_printer_by_host("192.168.1.10", 7125) == "voron"); // port defaults to 7125
    CHECK(config.find_printer_by_host("192.168.1.20", 7126) == "ender3");
    CHECK(config.find_printer_by_host("192.168.1.20", 7125).empty());
    CHECK(config.find_printer_by_host("192.168.1.30", 7125).empty());
}

TEST_CASE_METHOD(ConfigTestFixture, "Config: next_printer_id picks an id no printer uses",
                 "[core][config][multi-printer]") {
    const json host = {{"moonraker_host", "10.0.0.1"}};
    const std::pair<json, const char*> rows[] = {
        {{{"voron", host}}, "printer-2"},
        // The count suggests printer-3, which a delete left in use.
        {{{"printer-3", host}, {"printer-4", host}}, "printer-5"},
        // Plain settings under /printers are not printers.
        {{{"show_printer_switcher", true}, {"voron", host}}, "printer-2"},
    };
    for (const auto& [printers, expected] : rows) {
        INFO(printers.dump());
        set_data_for_plural_test({{"active_printer_id", "voron"}, {"printers", printers}});
        CHECK(config.next_printer_id() == expected);
    }
}

namespace {

/// Checks what a remove/archive left behind in @p printers, a /printers map that
/// started as @p before: the printer count, the active selection df() routes at, each
/// surviving printer's host and every non-printer settings key, unchanged.
void check_printers_after(Config& config, const json& printers, const json& before,
                          size_t expected_count, const std::string& expected_active) {
    CHECK(config.get_printer_ids().size() == expected_count);
    CHECK(config.get_active_printer_id() == expected_active);
    CHECK(config.get<std::string>("/active_printer_id", "") == expected_active);
    CHECK(config.df() == "/printers/" + expected_active + "/");
    for (const auto& id : config.get_printer_ids()) {
        INFO("printer: " << id);
        CHECK(printers[id]["moonraker_host"] == before[id]["moonraker_host"]);
    }
    for (const auto& [key, value] : before.items()) {
        if (!value.is_object()) {
            INFO("settings key: " << key);
            REQUIRE(printers.contains(key));
            CHECK(printers[key] == value);
        }
    }
}

const json kVoron = {{"moonraker_host", "192.168.1.10"}};
const json kEnder3 = {{"moonraker_host", "192.168.1.20"}};
const json kZortrax = {{"moonraker_host", "192.168.1.30"}};
const char* const kComment = "Show the printer switcher in the header.";

} // namespace

// The /printers map is MIXED. Alongside the printer objects it holds plain
// settings keys: show_printer_switcher (a bool, seeded by get_default_config())
// and _show_printer_switcher_comment (a string, shipped in
// config/settings.json.template). Every real config has at least the bool, so
// the rows below carry them wherever a printers-only map would hide a bug
// (prestonbrown/helixscreen#1210). nlohmann orders keys lexicographically, so a
// "_..." or "show_..." key is the FIRST entry when every printer id sorts after it.
TEST_CASE_METHOD(ConfigTestFixture, "Config: remove_printer keeps a valid active printer",
                 "[core][config][multi-printer][1210]") {
    struct Row {
        const char* name;
        json printers;
        const char* remove;
        size_t expected_count;
        const char* expected_active;
    };
    const Row rows[] = {
        {"removing the active printer selects the remaining one",
         {{"voron", kVoron}, {"ender3", kEnder3}},
         "voron",
         1,
         "ender3"},
        {"removing another printer keeps the active one",
         {{"voron", kVoron}, {"ender3", kEnder3}},
         "ender3",
         1,
         "voron"},
        {"the last printer is never removed", {{"voron", kVoron}}, "voron", 1, "voron"},
        {"the last-printer guard counts printers, not map entries",
         {{"_show_printer_switcher_comment", kComment},
          {"show_printer_switcher", true},
          {"voron", kVoron}},
         "voron",
         1,
         "voron"},
        {"an id naming a settings key erases nothing",
         {{"show_printer_switcher", true}, {"voron", kVoron}, {"zortrax", kZortrax}},
         "show_printer_switcher",
         2,
         "voron"},
        {"the auto-switch skips the comment string key",
         {{"_show_printer_switcher_comment", kComment}, {"voron", kVoron}, {"zortrax", kZortrax}},
         "voron",
         1,
         "zortrax"},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            set_data_for_plural_test({{"active_printer_id", "voron"}, {"printers", r.printers}});
            REQUIRE(config.set_active_printer("voron"));

            config.remove_printer(r.remove);

            check_printers_after(config, get_data()["printers"], r.printers, r.expected_count,
                                 r.expected_active);
        }
    }
}

// archive_printer(): the non-destructive removal stale-printer recovery uses.
// remove_printer() erases a fully configured printer (host, heaters, macros,
// sensors) with no way back; archive_printer() keeps a verbatim copy under
// /removed_printers.

TEST_CASE_METHOD(ConfigTestFixture, "Config: archive_printer keeps a valid active printer",
                 "[core][config][multi-printer][1210]") {
    struct Row {
        const char* name;
        json printers;
        const char* archive;
        size_t expected_count;
        const char* expected_active;
        bool archived; // false: /removed_printers is never created
    };
    const Row rows[] = {
        // remove_printer()'s contract: archiving the active printer leaves a valid selection
        {"archiving the active printer selects the remaining one",
         {{"voron", kVoron}, {"ender3", kEnder3}},
         "voron",
         1,
         "ender3",
         true},
        // No phantom duplicate for recovery UI to "restore" over a printer that never left
        {"the last printer is not archived", {{"voron", kVoron}}, "voron", 1, "voron", false},
        {"an unknown id is a no-op",
         {{"voron", kVoron}, {"ender3", kEnder3}},
         "does-not-exist",
         2,
         "voron",
         false},
        {"the auto-switch skips non-printer keys",
         {{"show_printer_switcher", false}, {"voron", kVoron}, {"zortrax", kZortrax}},
         "voron",
         1,
         "zortrax",
         true},
        {"every setting of the printer is kept",
         {{"voron",
           {{"moonraker_host", "192.168.1.10"},
            {"wizard_completed", false},
            {"printer_type", "voron-2-4"},
            {"nozzle_diameter", 0.4},
            {"favorite_macros", {"HOME_ALL", "PURGE_LINE"}},
            {"heaters", {{"extruder", {{"max_temp", 300}}}, {"bed", {{"max_temp", 120}}}}}}},
          {"ender3", kEnder3}},
         "voron",
         1,
         "ender3",
         true},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            set_data_for_plural_test({{"active_printer_id", "voron"}, {"printers", r.printers}});
            REQUIRE(config.set_active_printer("voron"));

            config.archive_printer(r.archive);

            check_printers_after(config, get_data()["printers"], r.printers, r.expected_count,
                                 r.expected_active);
            if (r.archived) {
                json archived = get_data()["removed_printers"][r.archive];
                CHECK(archived[Config::kArchivedAtKey].is_number_integer());
                archived.erase(Config::kArchivedAtKey);
                CHECK(archived == r.printers[r.archive]);
            } else {
                CHECK_FALSE(data_contains("removed_printers"));
            }
        }
    }
}

TEST_CASE_METHOD(ConfigTestFixture,
                 "Config: reset_to_defaults re-points the active printer at the fresh defaults",
                 "[core][config][multi-printer][1210]") {
    set_data_for_plural_test(
        {{"active_printer_id", "voron"},
         {"printers",
          {{"show_printer_switcher", false}, {"voron", {{"moonraker_host", "192.168.1.10"}}}}}});
    REQUIRE(config.set_active_printer("voron"));

    config.reset_to_defaults();

    // The defaults ship one printer keyed "default". A stale active id leaves
    // df() addressing a node that no longer exists — harmless until something
    // writes through it, which vivifies the ghost.
    REQUIRE(config.get_active_printer_id() == "default");
    REQUIRE(config.df() == "/printers/default/");
    REQUIRE(get_data()["printers"].contains("default"));

    config.set<int>(config.df() + "moonraker_port", 7126);
    REQUIRE(get_data()["printers"]["default"]["moonraker_port"].get<int>() == 7126);
    REQUIRE_FALSE(get_data()["printers"].contains("voron"));
}

// /removed_printers retention. Nothing reads the archive back yet, so an
// unbounded one is pure growth in settings.json and in every rolling backup of
// it.

TEST_CASE_METHOD(ConfigTestFixture,
                 "Config: archive_printer keeps only the most recently archived printers",
                 "[core][config][multi-printer][1210]") {
    const size_t total = Config::kMaxArchivedPrinters + 3;

    json printers = {{"show_printer_switcher", false},
                     // Never archived — keeps remove_printer()'s last-printer
                     // guard from firing partway through.
                     {"keeper", {{"moonraker_host", "10.0.0.1"}}}};
    std::vector<std::string> ids;
    for (size_t i = 0; i < total; i++) {
        std::string id = "printer-" + std::to_string(i);
        printers[id] = json{{"moonraker_host", "192.168.1." + std::to_string(i)}};
        ids.push_back(id);
    }
    set_data_for_plural_test({{"active_printer_id", "keeper"}, {"printers", printers}});
    REQUIRE(config.set_active_printer("keeper"));
    // Entries with no stamp or a garbage one count as older than any stamped one.
    get_data()["removed_printers"] = {
        {"legacy-unstamped", {{"moonraker_host", "172.16.0.1"}}},
        {"legacy-garbage", {{Config::kArchivedAtKey, "not-a-number"}}},
        {"legacy-null", {{Config::kArchivedAtKey, nullptr}}}};

    // Archive HIGHEST id first, so archive order is the reverse of key order:
    // a prune that sorted on the key rather than the stamp keeps the wrong set.
    for (size_t i = total; i-- > 0;) {
        config.archive_printer(ids[i]);
    }

    const json& archive = get_data()["removed_printers"];
    REQUIRE(archive.size() == Config::kMaxArchivedPrinters);

    for (size_t i = 0; i < total; i++) {
        INFO("printer index " << i);
        // printer-0 was archived last, so the survivors are the LOW indices.
        REQUIRE(archive.contains(ids[i]) == (i < Config::kMaxArchivedPrinters));
    }

    // Stamps are strictly ordered by archive order even though every archive
    // happened within the same wall-clock second.
    int64_t newer = 0;
    for (size_t i = 0; i < Config::kMaxArchivedPrinters; i++) {
        INFO("printer index " << i);
        REQUIRE(archive.at(ids[i]).contains(Config::kArchivedAtKey));
        const int64_t stamp = archive.at(ids[i]).at(Config::kArchivedAtKey).get<int64_t>();
        if (i > 0) {
            REQUIRE(stamp < newer);
        }
        newer = stamp;
    }
}

// Preset detection tests

// --- Config::save() symlink preservation tests ---

TEST_CASE_METHOD(ConfigTestFixture, "save preserves symlink when config path is a symlink",
                 "[config][save][symlink]") {
    namespace fs = std::filesystem;

    // Create a temp directory structure: real file lives in "target/", symlink in "link/"
    auto tmp = fs::temp_directory_path() / ("helix_test_symlink_" + std::to_string(getpid()));
    fs::create_directories(tmp / "target");
    fs::create_directories(tmp / "link");

    auto real_file = tmp / "target" / "helixconfig.json";
    auto symlink_path = tmp / "link" / "helixconfig.json";

    // Write initial content to real file
    {
        std::ofstream o(real_file);
        o << R"({"initial": true})";
    }

    // Create symlink pointing to real file
    fs::create_symlink(real_file, symlink_path);
    REQUIRE(fs::is_symlink(symlink_path));

    // Set up config to save through the symlink
    set_path(symlink_path.string());
    get_data() = {{"saved", true}, {"value", 42}};

    REQUIRE(config.save());

    // Symlink must still exist and point to the same target
    REQUIRE(fs::is_symlink(symlink_path));
    REQUIRE(fs::read_symlink(symlink_path) == real_file);

    // Real file must contain the new data
    std::ifstream in(real_file);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(content.find("\"saved\": true") != std::string::npos);
    REQUIRE(content.find("\"value\": 42") != std::string::npos);

    // Cleanup
    fs::remove_all(tmp);
}

// Tarball Default Detection Tests (Moonraker web update config clobber)

namespace {

/// A sandboxed install for tarball-default detection tests.
struct TarballTestEnv {
    BackupSandbox sandbox;
    std::filesystem::path dir;
    std::string config_path;
    std::string backup_dir;

    explicit TarballTestEnv(const std::string& name)
        : sandbox(name), dir(sandbox.dir), config_path((dir / "settings.json").string()),
          backup_dir((dir / ".helixscreen").string()) {}

    void write_config(const json& j) {
        std::ofstream o(config_path);
        o << j.dump(2);
    }

    void write_config_raw(const std::string& content) {
        std::ofstream o(config_path);
        o << content;
    }

    void write_backup(const json& j) {
        std::filesystem::create_directories(backup_dir);
        std::ofstream o(backup_dir + "/settings.json.backup");
        o << j.dump(2);
    }

    void write_backup_raw(const std::string& content) {
        std::filesystem::create_directories(backup_dir);
        std::ofstream o(backup_dir + "/settings.json.backup");
        o << content;
    }

    /// The installer's "this packaged config is here on purpose" marker,
    /// written beside settings.json.
    std::filesystem::path fresh_marker() const {
        return dir / app_constants::update::kFreshInstallMarker;
    }

    void write_fresh_marker() {
        std::ofstream o(fresh_marker());
    }
};

} // namespace

// An unreadable settings.json is set aside as .corrupt and replaced by the
// rolling backup, or by the defaults when the backup is missing or unreadable.
// A zero-byte file is what a power cut mid-write leaves behind.
TEST_CASE("Config::init() recovers an unreadable config from the backup or the defaults",
          "[core][config][corruption][integration][error_path]") {
    auto backup_for = [](const char* host, int brightness) {
        return json{{"config_version", kCurrentConfigVersion},
                    {"active_printer_id", "voron"},
                    {"brightness", brightness},
                    {"printers", {{"voron", {{"moonraker_host", host}}}}}}
            .dump(2);
    };
    struct Row {
        const char* name;
        const char* config;
        std::string backup; // empty: no backup file
        const char* host_ptr;
        const char* host;
        int brightness; // -1: not checked
    };
    const Row rows[] = {
        {"corrupt config, valid backup", "{{{{ not valid json !!!!", backup_for("10.0.0.5", 75),
         "/printers/voron/moonraker_host", "10.0.0.5", 75},
        {"corrupt config, no backup", "not json at all", "", "/printers/default/moonraker_host",
         "127.0.0.1", -1},
        {"corrupt config, corrupt backup", "{truncated", "also not valid json",
         "/printers/default/moonraker_host", "127.0.0.1", -1},
        {"zero-byte config, valid backup", "", backup_for("10.0.0.7", 61),
         "/printers/voron/moonraker_host", "10.0.0.7", 61},
        {"unreadable config, valid backup", "unreadable", backup_for("10.0.0.8", 62),
         "/printers/voron/moonraker_host", "10.0.0.8", 62},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            TarballTestEnv env("corrupt_recovery");
            env.write_config_raw(r.config);
            if (std::string_view(r.config) == "unreadable") {
                // Root reads it anyway and recovers it as corrupt instead
                ::chmod(env.config_path.c_str(), 0);
            }
            if (!r.backup.empty()) {
                env.write_backup_raw(r.backup);
            }

            Config test_config;
            test_config.init(env.config_path);

            CHECK(test_config.get<std::string>(r.host_ptr) == r.host);
            if (r.brightness >= 0) {
                CHECK(test_config.get<int>("/brightness") == r.brightness);
            }
            if (*r.config != '\0') {
                // Kept for diagnosis
                CHECK(std::filesystem::exists(env.config_path + ".corrupt"));
            }
        }
    }
}

// A packaged default with nothing better to restore stays, and the wizard runs.
TEST_CASE("Config::init() keeps a tarball default when no usable backup exists",
          "[core][config][moonraker-update]") {
    const json tarball_default = {{"preset", "ad5x"},
                                  {"wizard_completed", false},
                                  {"printer", {{"moonraker_host", "127.0.0.1"}}}};
    struct Row {
        const char* name;
        std::string backup; // empty: no backup file
    };
    const Row rows[] = {
        {"no backup (fresh install)", ""},
        {"the backup is also a tarball default", tarball_default.dump(2)},
        {"the backup is corrupt", "{{{{ not valid json"},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            TarballTestEnv env("tarball_kept");
            env.write_config(tarball_default);
            if (!r.backup.empty()) {
                env.write_backup_raw(r.backup);
            }

            Config test_config;
            test_config.init(env.config_path);

            CHECK(test_config.is_wizard_required());
        }
    }
}

// A versionless document can name no printer at all: the installer creates
// one holding only the keys it seeds. It must boot with the default printer
// and its defaults, not with an empty active printer id.
TEST_CASE("Config::init() gives a versionless config with no printer the default printer",
          "[core][config][moonraker-update]") {
    TarballTestEnv env("versionless_no_printer");
    bool device_blocks = false;

    SECTION("the installer's update-channel seed") {
        env.write_config({{"update", {{"channel", 1}}}});
    }
    SECTION("the seed with device blocks") {
        // Calibration under its old /display home, which the load moves to /input
        const json calibration = {{"valid", true}, {"a", 2.0}};
        env.write_config({{"update", {{"channel", 1}}},
                          {"display", {{"rotate", 180}, {"calibration", calibration}}}});
        device_blocks = true;
    }

    Config test_config;
    test_config.init(env.config_path);

    REQUIRE(test_config.get_active_printer_id() == "default");
    CHECK(test_config.get<std::string>("/printers/default/moonraker_host") == "127.0.0.1");
    CHECK(test_config.get<int>("/printers/default/moonraker_port") == 7125);
    CHECK(test_config.get<std::string>("/printers/default/heaters/bed") == "heater_bed");
    CHECK(test_config.get<int>("/update/channel") == 1);
    // Everything else a fresh install starts with, under the seeded keys.
    CHECK(test_config.get<std::string>("/log_path") == "/tmp/helixscreen.log");
    CHECK(test_config.get<int>("/gcode_viewer/tube_sides") == 4);
    if (device_blocks) {
        CHECK(test_config.get<bool>("/input/calibration/valid"));
        CHECK(test_config.get<double>("/input/calibration/a") == 2.0);
        CHECK(test_config.get<int>("/display/rotate") == 180);
        // A calibration the installer just seeded is not one to re-check.
        CHECK_FALSE(test_config.get<bool>("/input/calibration/recheck_pending", false));
    }

    auto on_disk = json::parse(std::ifstream(env.config_path));
    CHECK(on_disk.value("active_printer_id", "") == "default");
    CHECK(on_disk.value("config_version", 0) == kCurrentConfigVersion);
}

// Moonraker's web updater can leave the installer's minimal file where the
// user's config was. The rolling backup is the real config and must win over
// the fresh-install path for printerless documents.
TEST_CASE("Config::init() restores the backup over a printerless versionless config",
          "[core][config][moonraker-update]") {
    TarballTestEnv env("seed_doc_backup_wins");
    env.write_config({{"update", {{"channel", 1}}}});
    env.write_backup({{"config_version", kCurrentConfigVersion},
                      {"active_printer_id", "my-pi"},
                      {"update", {{"channel", 0}}},
                      {"printers", {{"my-pi", {{"moonraker_host", "192.168.1.50"}}}}}});

    Config test_config;
    test_config.init(env.config_path);

    CHECK(test_config.get_active_printer_id() == "my-pi");
    CHECK(test_config.get<std::string>("/printers/my-pi/moonraker_host") == "192.168.1.50");
    CHECK(test_config.get<int>("/update/channel") == 0);
    CHECK_FALSE(test_config.exists("/printers/default"));
}

// The fresh-install path is for documents that hold no printer at all. A real
// config, versioned or a shipped preset's versionless /printer, keeps its own
// shape and runs the migration chain.
TEST_CASE("Config::init() leaves a config with a printer off the fresh-install path",
          "[core][config][moonraker-update]") {
    TarballTestEnv env("versionless_with_printer");

    SECTION("a versionless preset with a /printer") {
        env.write_config({{"input", {{"calibration", {{"valid", true}, {"a", 2.0}}}}},
                          {"printer", {{"moonraker_host", "192.168.1.50"}}}});
        Config test_config;
        test_config.init(env.config_path);

        CHECK(test_config.get<std::string>("/printers/default/moonraker_host") == "192.168.1.50");
        CHECK_FALSE(test_config.get<bool>("/input/calibration/recheck_pending", false));
        CHECK_FALSE(test_config.exists("/log_path"));
    }
    SECTION("a versioned config with a printer") {
        env.write_config({{"config_version", kCurrentConfigVersion},
                          {"active_printer_id", "voron"},
                          {"printers", {{"voron", {{"moonraker_host", "192.168.1.60"}}}}}});
        Config test_config;
        test_config.init(env.config_path);

        CHECK(test_config.get_active_printer_id() == "voron");
        CHECK(test_config.get<std::string>("/printers/voron/moonraker_host") == "192.168.1.60");
        CHECK_FALSE(test_config.exists("/log_path"));
        CHECK_FALSE(test_config.exists("/printers/default"));
    }
}

// A config written by a newer build may keep its printers in a shape this build
// does not know. It must come through untouched, with no default printer added.
TEST_CASE("Config::init() adds no default printer to a config from a newer build",
          "[core][config][moonraker-update]") {
    TarballTestEnv env("newer_build_printers");
    const json printers = {{"show_printer_switcher", true},
                           {"list", json::array({{{"id", "voron"}}})}};
    env.write_config({{"config_version", kCurrentConfigVersion + 1}, {"printers", printers}});

    Config test_config;
    test_config.init(env.config_path);

    auto on_disk = json::parse(std::ifstream(env.config_path));
    CHECK(on_disk.value("config_version", 0) == kCurrentConfigVersion + 1);
    CHECK(on_disk["printers"] == printers);
    CHECK_FALSE(on_disk.contains("active_printer_id"));
}

TEST_CASE("Config::init() keeps a shipped preset when the installer marked a fresh install",
          "[core][config][moonraker-update]") {
    TarballTestEnv env("tarball_fresh_marker");

    // assets/config/presets/k1.json in shape: a platform preset carrying the
    // display rotation the panel physically needs.
    env.write_config({{"preset", "k1"},
                      {"wizard_completed", false},
                      {"display", {{"rotate", 270}, {"rotation_probed", true}}},
                      {"printer", {{"heaters", {{"bed", "heater_bed"}}}}}});

    // A stale rolling backup left behind by an earlier install. Without the
    // marker this would replace the preset wholesale.
    env.write_backup({{"config_version", kCurrentConfigVersion},
                      {"active_printer_id", "other"},
                      {"wizard_completed", true},
                      {"brightness", 80},
                      {"display", {{"rotate", 0}}},
                      {"printers", {{"other", {{"moonraker_host", "192.168.1.50"}}}}}});

    env.write_fresh_marker();

    Config test_config;
    test_config.init(env.config_path);

    REQUIRE(test_config.get<int>("/display/rotate", -1) == 270);
    REQUIRE(test_config.get<int>("/brightness", -1) == -1);
    REQUIRE(test_config.is_wizard_required());

    // One-shot: the marker only ever answers for the config it shipped beside,
    // so a later unversioned document must not inherit its verdict.
    REQUIRE_FALSE(std::filesystem::exists(env.fresh_marker()));
}

TEST_CASE("Config::init() discards a shipped preset with no fresh-install marker",
          "[core][config][moonraker-update]") {
    TarballTestEnv env("tarball_no_marker_clobber");

    // Byte-for-byte what a fresh install ships - but Moonraker's type:web
    // rmtree() + re-extract puts the identical file here after destroying the
    // user's config, and takes the installer's marker with it.
    env.write_config({{"preset", "k1"},
                      {"wizard_completed", false},
                      {"display", {{"rotate", 270}, {"rotation_probed", true}}},
                      {"printer", {{"heaters", {{"bed", "heater_bed"}}}}}});

    env.write_backup({{"config_version", kCurrentConfigVersion},
                      {"active_printer_id", "my-k1"},
                      {"wizard_completed", true},
                      {"brightness", 80},
                      {"display", {{"rotate", 90}}},
                      {"printers", {{"my-k1", {{"moonraker_host", "192.168.1.50"}}}}}});

    Config test_config;
    test_config.init(env.config_path);

    REQUIRE(test_config.get<std::string>("/printers/my-k1/moonraker_host") == "192.168.1.50");
    REQUIRE(test_config.get<int>("/brightness", -1) == 80);
    REQUIRE(test_config.get<int>("/display/rotate", -1) == 90);
    REQUIRE_FALSE(test_config.is_wizard_required());
}

namespace {

/// A below-floor document of a remote-UI install: its printer lives on another host.
json below_floor_backup() {
    return {{"config_version", 5},
            {"wizard_completed", true},
            {"active_printer_id", "voron"},
            {"printers",
             {{"voron",
               {{"moonraker_host", "192.168.1.77"},
                {"moonraker_port", 7126},
                {"wizard_completed", true}}}}}};
}

// TEST_MIRROR_OK: read_json_file() parses a fixture file; it shares only its name with the filament
// catalog loader
json read_json_file(const std::string& file) {
    return json::parse(helix::text_io::read_file(file).value_or(""), nullptr, false);
}

} // namespace

TEST_CASE("Config::init() keeps a below-floor backup it restores",
          "[core][config][moonraker-update][migration]") {
    TarballTestEnv env("floor_backup");
    SECTION("over a tarball default") {
        env.write_config({{"preset", "ad5m"},
                          {"wizard_completed", false},
                          {"printer", {{"moonraker_host", "127.0.0.1"}}}});
    }
    SECTION("over a corrupt config") {
        env.write_config_raw("{{{{ not valid json");
    }
    env.write_backup(below_floor_backup());

    Config test_config;
    test_config.init(env.config_path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE(test_config.get_active_printer_id() == "default");
    REQUIRE(read_json_file(env.config_path + ".pre-migration") == below_floor_backup());
    REQUIRE(read_json_file(env.backup_dir + "/settings.json.backup") == below_floor_backup());
}

TEST_CASE("Config::init() carries the Moonraker connection across the migration floor",
          "[core][config][migration]") {
    TarballTestEnv env("floor_connection");

    SECTION("printers map") {
        env.write_config(below_floor_backup());
    }
    SECTION("single /printer object") {
        env.write_config({{"config_version", 3},
                          {"printer",
                           {{"moonraker_host", "192.168.1.77"},
                            {"moonraker_port", 7126},
                            {"moonraker_api_key", "abc123"}}}});
    }

    Config test_config;
    test_config.init(env.config_path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE(test_config.get<std::string>(test_config.df() + "moonraker_host") == "192.168.1.77");
    REQUIRE(test_config.get<int>(test_config.df() + "moonraker_port") == 7126);
    REQUIRE(test_config.is_wizard_required());
}

TEST_CASE("Config::init() carries the update channel across the migration floor",
          "[core][config][migration]") {
    // The installer seeds the channel into a legacy backup, which is always
    // below the floor; restored over a versionless settings.json, it is what
    // decides the channel the app boots on.
    TarballTestEnv env("floor_update_channel");
    env.write_config({{"wizard_completed", false}, {"printer", {{"moonraker_host", "127.0.0.1"}}}});
    json legacy = below_floor_backup();
    legacy["config_version"] = 8;
    legacy["update"] = {{"channel", 1}};
    std::filesystem::create_directories(env.backup_dir);
    std::ofstream(env.backup_dir + "/helixconfig.json.backup") << legacy.dump(2);

    Config test_config;
    test_config.init(env.config_path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE(test_config.get<int>("/update/channel", -1) == 1);
}

// v9→v10: each "power" widget becomes the next power_device instance on its panel,
// numbered past the highest one any page of that panel already holds.
TEST_CASE("Config: v9→v10 renumbers power widgets past the panel's highest power_device",
          "[core][config][migration][v10]") {
    json power_page = {{"widgets", json::array({{{"id", "power"}}, {{"id", "temps"}}})}};
    json v9_config = {
        {"config_version", 9},
        {"active_printer_id", "k1c"},
        {"printers",
         {{"show_printer_switcher", false},
          {"k1c",
           {{"panel_widgets",
             {{"home",
               {{"pages", json::array({{{"widgets", json::array({{{"id", "power_device:3"}}})}},
                                       power_page,
                                       {{"widgets", json::array({{{"id", "power"}}})}}})}}},
              {"controls", {{"pages", json::array({power_page})}}}}}}}}}};

    SettingsFile file("helix_test_v9_to_v10", v9_config);
    BackupSandbox guard;
    Config test_config;
    test_config.init(file.path);

    const std::string home = "/printers/k1c/panel_widgets/home/pages/";
    CHECK(test_config.get<std::string>(home + "1/widgets/0/id") == "power_device:4");
    CHECK(test_config.get<std::string>(home + "2/widgets/0/id") == "power_device:5");
    CHECK(test_config.get<std::string>(home + "1/widgets/0/config/device") == "__all__");
    CHECK(test_config.get<std::string>(home + "1/widgets/0/config/icon") == "power_cycle");
    CHECK(test_config.get<std::string>(home + "1/widgets/1/id") == "temps");
    // Another panel counts from its own widgets.
    CHECK(test_config.get<std::string>(
              "/printers/k1c/panel_widgets/controls/pages/0/widgets/0/id") == "power_device:1");
}

// v10→v11 migration: PID heat rates to shared thermal path + strip heating phases

TEST_CASE("Config: v10→v11 migration moves heat rates and strips heating phases",
          "[core][config][migration][v11]") {
    json v10_config = {
        {"config_version", 10},
        {"calibration",
         {{"pid_history",
           {{"extruder", {{"heat_rate", 1.25}, {"oscillation_duration", 3.5}}},
            {"heater_bed", {{"heat_rate", 0.42}, {"oscillation_duration", 8.0}}}}}}},
        {"print_start_history",
         {{"entries",
           json::array({{{"phases", {{"0", 5.0}, {"1", 10.0}, {"3", 30.0}, {"4", 20.0}}}},
                        {{"phases", {{"0", 6.0}, {"3", 25.0}, {"4", 15.0}}}},
                        {{"no_phases", true}}})}}},
        {"printer", {{"moonraker_host", "127.0.0.1"}, {"moonraker_port", 7125}}}};

    SettingsFile file("helix_test_v10_to_v11", v10_config);

    BackupSandbox guard;
    Config test_config;
    test_config.init(file.path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);

    // Heat rates should be at new location
    REQUIRE(test_config.get<double>("/thermal/rates/extruder/heat_rate") == Catch::Approx(1.25));
    REQUIRE(test_config.get<double>("/thermal/rates/heater_bed/heat_rate") == Catch::Approx(0.42));

    // Old heat_rate keys should be gone
    REQUIRE_FALSE(test_config.exists("/calibration/pid_history/extruder/heat_rate"));
    REQUIRE_FALSE(test_config.exists("/calibration/pid_history/heater_bed/heat_rate"));

    // Oscillation duration should be preserved
    REQUIRE(test_config.get<double>("/calibration/pid_history/extruder/oscillation_duration") ==
            Catch::Approx(3.5));
    REQUIRE(test_config.get<double>("/calibration/pid_history/heater_bed/oscillation_duration") ==
            Catch::Approx(8.0));

    // Heating phase durations (keys "3" and "4") should be stripped. The later
    // v24->v25 migration names whatever survives, so the surviving keys are
    // checked by name.
    auto entries = test_config.get<json>("/print_start_history/entries");
    REQUIRE(entries.size() == 3);

    // First entry: had phases 0, 1, 3, 4 → should keep 0, 1
    REQUIRE(entries[0]["phases"].contains("IDLE"));
    REQUIRE(entries[0]["phases"].contains("INITIALIZING"));
    REQUIRE_FALSE(entries[0]["phases"].contains("HEATING_BED"));
    REQUIRE_FALSE(entries[0]["phases"].contains("HEATING_NOZZLE"));

    // Second entry: had phases 0, 3, 4 → should keep 0
    REQUIRE(entries[1]["phases"].contains("IDLE"));
    REQUIRE_FALSE(entries[1]["phases"].contains("HEATING_BED"));
    REQUIRE_FALSE(entries[1]["phases"].contains("HEATING_NOZZLE"));

    // Third entry: no phases key → unchanged
    REQUIRE(entries[2].contains("no_phases"));
    REQUIRE_FALSE(entries[2].contains("phases"));
}

TEST_CASE("Config: v11→v12 migration consolidates chamber keys for all printers",
          "[core][config][migration][v12]") {
    json v11_config = {
        {"config_version", 11},
        {"active_printer_id", "k1c"},
        {"printers",
         {{"k1c",
           {{"printer",
             {{"chamber_sensor", "temperature_sensor chamber_temp"},
              {"chamber_heater", "temperature_fan chamber_fan"}}}}},
          {"voron", {{"printer", {{"chamber_sensor", "temperature_sensor chamber"}}}}},
          {"bare", {{"heaters", {{"bed", "heater_bed"}}}}}}}};

    SettingsFile file("helix_test_v11_to_v12", v11_config);

    BackupSandbox guard;
    Config test_config;
    test_config.init(file.path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);

    // k1c: both keys moved to canonical paths
    REQUIRE(test_config.get<std::string>("/printers/k1c/temp_sensors/chamber") ==
            "temperature_sensor chamber_temp");
    REQUIRE(test_config.get<std::string>("/printers/k1c/heaters/chamber") ==
            "temperature_fan chamber_fan");
    REQUIRE_FALSE(test_config.exists("/printers/k1c/printer/chamber_sensor"));
    REQUIRE_FALSE(test_config.exists("/printers/k1c/printer/chamber_heater"));
    // Empty /printer subkey removed after migration
    REQUIRE_FALSE(test_config.exists("/printers/k1c/printer"));

    // voron: sensor-only migration still works
    REQUIRE(test_config.get<std::string>("/printers/voron/temp_sensors/chamber") ==
            "temperature_sensor chamber");
    REQUIRE_FALSE(test_config.exists("/printers/voron/printer/chamber_sensor"));
    REQUIRE_FALSE(test_config.exists("/printers/voron/printer"));

    // bare: no chamber keys to migrate, untouched
    REQUIRE(test_config.get<std::string>("/printers/bare/heaters/bed") == "heater_bed");
    REQUIRE_FALSE(test_config.exists("/printers/bare/temp_sensors/chamber"));
}

// v15→v16 migration: screensaver off on BASIC/EMBEDDED tier with Flying Toasters

// A pre-v16 config carrying Flying Toasters (type 1) on a BASIC or EMBEDDED tier
// is switched off and queues a one-time notice; any other tier or screensaver,
// or a config already at v16, is left as it is.
TEST_CASE("Config: v15→v16 migration disables Flying Toasters on constrained tiers",
          "[config][migration][v16]") {
    struct TierGuard {
        ~TierGuard() {
            helix::config_testing::set_forced_tier_for_migration(std::nullopt);
        }
    };
    TierGuard tier_guard; // Resets the override even if a row fails

    struct Row {
        const char* name;
        helix::PlatformTier tier;
        int version;
        int type;
        const char* expected;
        bool notice;
    };
    const Row rows[] = {
        {"BASIC tier, Flying Toasters", helix::PlatformTier::BASIC, 15, 1, "off", true},
        {"EMBEDDED tier, Flying Toasters", helix::PlatformTier::EMBEDDED, 15, 1, "off", true},
        {"STANDARD tier, Flying Toasters", helix::PlatformTier::STANDARD, 15, 1, "toasters", false},
        {"BASIC tier, Starfield", helix::PlatformTier::BASIC, 15, 2, "starfield", false},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            helix::config_testing::set_forced_tier_for_migration(r.tier);
            SettingsFile file(
                "helix_test_v15_to_v16",
                {{"config_version", r.version}, {"display", {{"screensaver_type", r.type}}}});
            BackupSandbox guard;
            Config test_config;
            test_config.init(file.path);

            REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);
            CHECK(test_config.get<std::string>("/display/screensaver_type", "") == r.expected);
            if (r.notice) {
                CHECK(
                    test_config.get<bool>("/display/screensaver_migration_notice_pending", false));
            } else {
                CHECK_FALSE(test_config.exists("/display/screensaver_migration_notice_pending"));
            }
        }
    }
}

TEST_CASE("Config: v16→v17 migration renames retired Voron printer_image IDs",
          "[core][config][migration][v17]") {
    json v16_config = {{"config_version", 16},
                       {"active_printer_id", "voron24"},
                       {"printers",
                        {{"voron24", {{"printer_image", "shipped:voron-24r2"}}},
                         {"voron0", {{"printer_image", "shipped:voron-0-2"}}},
                         {"sw", {{"printer_image", "shipped:voron-switchwire"}}},
                         {"custom", {{"printer_image", "custom:my-printer"}}},
                         {"auto", {{"printer_image", ""}}},
                         {"none", {{"heaters", {{"bed", "heater_bed"}}}}}}}};

    SettingsFile file("helix_test_v16_to_v17_rename", v16_config);

    BackupSandbox guard;
    Config test_config;
    test_config.init(file.path);

    REQUIRE(test_config.get<int>("/config_version") == kCurrentConfigVersion);

    REQUIRE(test_config.get<std::string>("/printers/voron24/printer_image") == "shipped:voron-v2");
    REQUIRE(test_config.get<std::string>("/printers/voron0/printer_image") == "shipped:voron-v0");
    REQUIRE(test_config.get<std::string>("/printers/sw/printer_image") ==
            "shipped:voron-switchwire");
    REQUIRE(test_config.get<std::string>("/printers/custom/printer_image") == "custom:my-printer");
    REQUIRE(test_config.get<std::string>("/printers/auto/printer_image", "missing") == "");
    REQUIRE_FALSE(test_config.exists("/printers/none/printer_image"));
}

// Test-Mode Backup Isolation Tests (#1105)
//
// `--test` declares its own config (config/settings-test.json) but the backup
// cascade searched PRODUCTION locations (/var/lib/helixscreen/, $HOME/.helixscreen/).
// A missing test config was therefore silently overwritten with a stale real
// config, and saving in test mode clobbered the real user's rolling backup with
// test data. Test mode must never read or write production backups.

namespace {

/// RAII: force RuntimeConfig::test_mode; the whole config is restored on exit.
struct ConfigTestModeGuard {
    ScopedRuntimeConfig scoped_config;
    explicit ConfigTestModeGuard(bool enabled) {
        get_runtime_config()->test_mode = enabled;
    }
};

/// A recognizable "production" backup — marker values that must never leak into
/// a test-mode config.
json production_backup_json() {
    return json{{"config_version", kCurrentConfigVersion},
                {"active_printer_id", "real-production-printer"},
                {"brightness", 42},
                {"wizard_completed", true},
                {"printers", {{"real-production-printer", {{"moonraker_host", "10.9.9.9"}}}}}};
}

} // namespace

// Test mode reads no production backup: neither to replace a missing config nor
// to adopt one over a versionless (tarball-default) config. Production keeps both.
TEST_CASE("Config::init() adopts a production backup only outside test mode",
          "[core][config][test-mode][backup-isolation]") {
    struct Row {
        const char* name;
        bool test_mode;
        bool tarball_config; // false: no settings file at all
        bool adopted;
    };
    const Row rows[] = {
        {"test mode, missing config", true, false, false},
        {"production, missing config", false, false, true},
        {"test mode, tarball-default config", true, true, false},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            BackupSandbox env("backup_adopt");
            env.write_primary_backup(production_backup_json());
            REQUIRE(env.primary_backup_exists()); // a backup IS available
            if (r.tarball_config) {
                // config_version absent: tarball detection would fire outside test mode
                std::ofstream(env.config_path())
                    << json{{"preset", "ad5x"},
                            {"wizard_completed", false},
                            {"printers", {{"default", {{"moonraker_host", "127.0.0.1"}}}}}}
                           .dump(2);
            } else {
                REQUIRE_FALSE(std::filesystem::exists(env.config_path()));
            }
            ConfigTestModeGuard test_mode(r.test_mode);

            Config test_config;
            test_config.init(env.config_path());

            CHECK((test_config.get<std::string>("/active_printer_id", "") ==
                   "real-production-printer") == r.adopted);
            CHECK((test_config.get<int>("/brightness", 0) == 42) == r.adopted);
            if (!r.adopted) {
                CHECK(test_config.get<std::string>(
                          "/printers/real-production-printer/moonraker_host", "") == "");
            }
        }
    }
}

// Rolling-backup writes from save()

namespace {

/// A config whose only meaningful variable is whether setup ever completed.
/// config_version is CURRENT so tarball detection (which triggers on
/// config_version == 0) cannot adopt the backup over it.
json wizard_state_config_json(bool wizard_completed) {
    return json{
        {"config_version", kCurrentConfigVersion},
        {"active_printer_id", "fresh"},
        {"wizard_completed", wizard_completed},
        {"brightness", 7},
        {"printers",
         {{"fresh", {{"moonraker_host", "127.0.0.1"}, {"wizard_completed", wizard_completed}}}}}};
}

} // namespace

// The single-slot rolling backup is the only recovery copy of the user's real
// config. save() refreshes it only outside test mode and only once setup is
// complete: test data and a wizard-incomplete config (preset defaults, not user
// data) must never replace it, and the setup-in-progress config must not reach
// the fallback tier either. The wizard rows differ in exactly one bit, so the
// guard cannot be satisfied by disabling rolling backups altogether.
TEST_CASE("Config::save() refreshes the rolling backup only for a finished production config",
          "[core][config][test-mode][backup-isolation][wizard]") {
    struct Row {
        const char* name;
        bool test_mode;
        bool wizard_completed;
        bool prior_backup;
        int backup_brightness; // 0: no primary backup afterwards
        const char* backup_printer;
    };
    const Row rows[] = {
        {"test mode writes no backup", true, true, false, 0, nullptr},
        {"production writes one", false, true, false, 9, "fresh"},
        {"an incomplete wizard keeps the old backup", false, false, true, 42,
         "real-production-printer"},
        {"a completed wizard refreshes the old backup", false, true, true, 9, "fresh"},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            BackupSandbox env("rolling_backup_write");
            helix::ScopedEnv config_dir_guard("HELIX_CONFIG_DIR", nullptr);
            if (r.prior_backup) {
                env.write_primary_backup(production_backup_json());
                REQUIRE(env.read_primary_backup().value("brightness", 0) == 42);
            }
            std::ofstream(env.config_path())
                << wizard_state_config_json(r.wizard_completed).dump(2);
            ConfigTestModeGuard test_mode(r.test_mode);

            Config test_config;
            test_config.init(env.config_path());
            REQUIRE(test_config.is_wizard_required() == !r.wizard_completed);

            test_config.set("/brightness", 9);
            REQUIRE(test_config.save());

            if (r.backup_brightness == 0) {
                CHECK_FALSE(env.primary_backup_exists());
            } else {
                REQUIRE(env.primary_backup_exists());
                CHECK(env.read_primary_backup().value("brightness", 0) == r.backup_brightness);
                CHECK(env.read_primary_backup().value("active_printer_id", "") == r.backup_printer);
            }
            if (r.test_mode || !r.wizard_completed) {
                CHECK_FALSE(
                    std::filesystem::exists(app_constants::update::config_backup_fallback()));
            }
        }
    }
}

// The rolling backups belong to the printer's installed HelixScreen. A copy
// beside it (set_writes_shared_backups(false), as Application sets it) still
// restores a missing config from them, and never writes or removes them.
TEST_CASE("Config: a copy that is not the printer's install leaves its rolling backups alone",
          "[core][config][backup-isolation][side_install]") {
    BackupSandbox env("side_install_backup");
    helix::ScopedEnv config_dir_guard("HELIX_CONFIG_DIR", nullptr);
    ConfigTestModeGuard test_mode(false);
    env.write_primary_backup(production_backup_json());
    const std::string env_backup = app_constants::update::env_backup_primary();

    SECTION("init, save and a factory reset write nothing there") {
        std::ofstream(env.config_path()) << wizard_state_config_json(true).dump(2);
        std::ofstream(std::filesystem::path(env.config_path()).parent_path() / "helixscreen.env")
            << "HELIX_LOG_LEVEL=debug\n";
        Config test_config;
        test_config.set_writes_shared_backups(false);
        test_config.init(env.config_path());
        test_config.set("/brightness", 9);
        REQUIRE(test_config.save());

        CHECK(env.read_primary_backup().value("brightness", 0) == 42);
        CHECK_FALSE(std::filesystem::exists(app_constants::update::config_backup_fallback()));
        CHECK_FALSE(std::filesystem::exists(env_backup));

        test_config.reset_to_defaults();
        CHECK(env.primary_backup_exists());
    }

    SECTION("a missing config is still restored from them") {
        Config test_config;
        test_config.set_writes_shared_backups(false);
        test_config.init(env.config_path());

        CHECK(test_config.get<std::string>("/active_printer_id", "") == "real-production-printer");
    }
}

TEST_CASE("Config::resolve_path applies HELIX_CONFIG_DIR without losing the filename",
          "[core][config]") {
    struct Row {
        const char* override_dir; // nullptr: unset
        const char* path;
        const char* expected;
    };
    const Row rows[] = {
        {nullptr, "config/settings.json", "config/settings.json"},
        {"", "config/settings.json", "config/settings.json"},
        // The test/prod distinction rides on the filename, so it must survive.
        {"/opt/helix-config", "config/settings.json", "/opt/helix-config/settings.json"},
        {"/opt/helix-config", "config/settings-test.json", "/opt/helix-config/settings-test.json"},
        {"/opt/helix-config/", "config/settings.json", "/opt/helix-config/settings.json"},
    };
    for (const Row& r : rows) {
        CAPTURE(r.override_dir ? r.override_dir : "(unset)", r.path);
        helix::ScopedEnv env("HELIX_CONFIG_DIR", r.override_dir);
        CHECK(Config::resolve_path(r.path) == r.expected);
    }

    // The banner and init() must agree about where settings live.
    const std::filesystem::path dir(helix::test::unique_temp_dir("helix-resolve-path-init"));
    std::filesystem::remove_all(dir);
    helix::ScopedEnv env("HELIX_CONFIG_DIR", dir.string().c_str());

    Config cfg;
    cfg.init("config/settings-test.json");
    cfg.set("/brightness", 5);
    REQUIRE(cfg.save());

    const std::string expected = Config::resolve_path("config/settings-test.json");
    REQUIRE(expected == (dir / "settings-test.json").string());
    REQUIRE(std::filesystem::exists(expected));

    std::filesystem::remove_all(dir);
}

// init() must persist migrations through save()'s atomic temp-file + rename
// path, not a bare truncate-in-place ofstream.
//
// Content alone cannot tell the two apart — both end up writing the same JSON.
// What distinguishes them is HOW the bytes land: save() writes a sibling .tmp,
// fsyncs it, and rename()s it over the config, so settings.json is a brand new
// inode and the old one keeps its complete pre-migration contents until the
// instant it is replaced. `std::ofstream o(path)` truncates the live file and
// streams into it, so the same inode passes through a zero-length state — which
// is exactly what a power cut during first-boot migration would freeze in
// place. The inode/hard-link assertions below are the ones that discriminate;
// the content assertions state what the user actually cares about.

TEST_CASE("Config::init() persists migrations by atomic replace, not truncate-in-place",
          "[core][config][migration][atomic-save]") {
    BackupSandbox env("migration_atomic_persist");
    helix::ScopedEnv config_dir_guard("HELIX_CONFIG_DIR", nullptr);
    ConfigTestModeGuard test_mode(true);

    namespace fs = std::filesystem;
    const fs::path cfg = env.dir / "settings.json";

    // Root-level display_rotate makes init() migrate and persist.
    {
        std::ofstream o(cfg);
        o << json{{"config_version", kCurrentConfigVersion},
                  {"active_printer_id", "voron"},
                  {"wizard_completed", true},
                  {"display_rotate", 90},
                  {"brightness", 55},
                  {"printers", {{"voron", {{"moonraker_host", "192.168.1.10"}}}}}}
                 .dump(2);
    }

    // A second name for the original inode.
    const fs::path witness = env.dir / "witness.json";
    fs::create_hard_link(cfg, witness);

    struct stat before {};
    REQUIRE(::stat(cfg.c_str(), &before) == 0);

    Config test_config;
    test_config.init(cfg.string());

    REQUIRE(test_config.get<int>("/display/rotate", -1) == 90);

    json on_disk;
    REQUIRE_NOTHROW(on_disk = json::parse(std::ifstream(cfg)));
    REQUIRE(on_disk.contains("display"));
    REQUIRE(on_disk["display"].value("rotate", -1) == 90);
    REQUIRE_FALSE(on_disk.contains("display_rotate"));
    REQUIRE(on_disk.value("brightness", 0) == 55);
    REQUIRE(on_disk.value("config_version", 0) == kCurrentConfigVersion);
    REQUIRE(on_disk["printers"]["voron"].value("moonraker_host", "") == "192.168.1.10");

    // A temp file renamed into place gives settings.json a new inode, and the
    // original is never edited, so a power cut leaves no half-written file.
    struct stat after {};
    REQUIRE(::stat(cfg.c_str(), &after) == 0);
    REQUIRE(before.st_ino != after.st_ino);

    json witness_json;
    REQUIRE_NOTHROW(witness_json = json::parse(std::ifstream(witness)));
    REQUIRE(witness_json.value("display_rotate", -1) == 90);
    REQUIRE(witness_json.value("brightness", 0) == 55);

    REQUIRE(helix::test::staging_files_beside(cfg.string()) == 0);
}

TEST_CASE("Config::init() loads a read-only settings.json instead of condemning it as corrupt",
          "[core][config][read-only][data-loss]") {
    if (::geteuid() == 0) {
        SKIP("running as root: mode 0444 does not block open(O_WRONLY)");
    }

    BackupSandbox env("read_only_config_load");
    helix::ScopedEnv config_dir_guard("HELIX_CONFIG_DIR", nullptr);
    ConfigTestModeGuard test_mode(true);

    namespace fs = std::filesystem;
    const fs::path cfg = env.dir / "settings.json";

    // A complete, already-migrated config: nothing here should trigger a rewrite,
    // so the only thing under test is whether init() can READ an unwritable file.
    {
        std::ofstream o(cfg);
        o << json{{"config_version", kCurrentConfigVersion},
                  {"active_printer_id", "voron"},
                  {"wizard_completed", true},
                  {"brightness", 55},
                  {"printers", {{"voron", {{"moonraker_host", "192.168.1.10"}}}}}}
                 .dump(2);
    }
    fs::permissions(cfg, fs::perms::owner_read);

    Config test_config;
    test_config.init(cfg.string());

    // The user's settings are intact. Reading with std::fstream (default openmode
    // in|out) fails to open a 0444 file, yields an empty parse, and sends init()
    // down the corrupt-file path — which renames settings.json to .corrupt and
    // resets to factory defaults. That silently destroys the config of any user
    // whose settings.json ends up root-owned or read-only.
    REQUIRE(test_config.get<int>("/brightness", -1) == 55);
    REQUIRE(test_config.get<std::string>("/printers/voron/moonraker_host", "") == "192.168.1.10");
    REQUIRE_FALSE(test_config.is_wizard_required());

    // ...and it was not condemned.
    fs::permissions(cfg, fs::perms::owner_all);
    REQUIRE_FALSE(fs::exists(cfg.string() + ".corrupt"));
    REQUIRE(fs::exists(cfg));
}

// Invalid UTF-8 must not cost the user their settings (#1493).
//
// nlohmann's default error handler is error_handler_t::strict: dump() throws
// json::type_error.316 on a string holding a byte no UTF-8 decoder accepts.
// The strings that reach settings.json are the ones nothing validates — SSIDs,
// printer and tool names, file names — so the document has to stay writable
// with the offending bytes replaced, not be dropped whole.

TEST_CASE("Config::save() persists a document holding invalid UTF-8",
          "[core][config][save][utf8]") {
    BackupSandbox env("save_invalid_utf8");
    helix::ScopedEnv config_dir_guard("HELIX_CONFIG_DIR", nullptr);
    ConfigTestModeGuard test_mode(true);

    const std::string cfg = env.config_path();

    Config test_config;
    test_config.init(cfg);
    test_config.set<int>("/brightness", 42);
    // 0xFF is not a legal UTF-8 lead byte in any position.
    test_config.set<std::string>("/printers/default/printer_name",
                                 std::string("Voron \xff\xfe 2.4"));

    REQUIRE(test_config.save());

    std::ifstream in(cfg);
    REQUIRE(in.good());
    json on_disk = json::parse(in);

    // Every other setting the user changed is on disk.
    CHECK(on_disk["brightness"] == 42);
    // The offending string is stored with the bad bytes replaced, and nothing
    // that could be preserved was thrown away.
    REQUIRE(on_disk["printers"]["default"].contains("printer_name"));
    const std::string name = on_disk["printers"]["default"]["printer_name"].get<std::string>();
    CHECK(name.rfind("Voron ", 0) == 0);
    CHECK(name.find(" 2.4") != std::string::npos);
    CHECK(name.find('\xff') == std::string::npos);
}

// Factory defaults: the whole document, compared with ==
