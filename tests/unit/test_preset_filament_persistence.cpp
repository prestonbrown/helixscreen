// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// /preset_materials holds one object per quick-material slot: the v18 to v19
// migration from strings, and MaterialSettingsManager's per-slot filament. The
// migration runs through the public Config::init() path, in a sandboxed
// HELIX_CONFIG_DIR.

#include "../helix_test_fixture.h"
#include "../test_helpers/material_settings_manager_test_access.h"
#include "config.h"
#include "filament_catalog.h"
#include "material_settings_manager.h"

#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;

// Migration v18 -> v19: /preset_materials strings -> objects

namespace {

class MigrationV19Fixture {
  protected:
    Config config;
    std::string temp_dir;
    std::string config_path;
    std::string saved_config_dir_;
    bool had_config_dir_ = false;

    void SetUp() {
        temp_dir =
            (fs::temp_directory_path() / ("helix_migration_v19_test_" + std::to_string(::getpid())))
                .string();
        fs::remove_all(temp_dir);
        fs::create_directories(temp_dir);

        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        // Sandbox backup-restore search paths into the temp dir.
        setenv("HELIX_CONFIG_DIR", temp_dir.c_str(), 1);

        config_path = temp_dir + "/settings.json";
    }

    void TearDown() {
        fs::remove_all(temp_dir);
        if (had_config_dir_) {
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_CONFIG_DIR");
        }
        config.clear_path();
    }

    // Write a settings.json with the given JSON contents, then init Config from it
    // so the real versioned migrations run.
    void write_and_init(const json& contents) {
        std::ofstream f(config_path);
        f << contents.dump(2);
        f.close();
        config.init(config_path);
    }

  public:
    MigrationV19Fixture() {
        SetUp();
    }
    ~MigrationV19Fixture() {
        TearDown();
    }
};

} // namespace

TEST_CASE_METHOD(MigrationV19Fixture,
                 "Config migration v19: preset_materials strings become objects",
                 "[config][migration]") {
    // A branded object beside the strings survives untouched.
    const json branded = {{"type", "PLA"},        {"filament_id", "orca_bambu_pla_matte"},
                          {"brand", "Bambu Lab"}, {"name", "PLA Matte"},
                          {"nozzle", 220},        {"bed", 55}};
    write_and_init({{"config_version", 18},
                    {"active_printer_id", "default"},
                    {"preset_materials", json::array({"PLA", branded, "ABS", "TPU"})}});

    REQUIRE(config.get<int>("/config_version") == kCurrentConfigVersion);
    const json& arr = config.get_json("/preset_materials");
    REQUIRE(arr.is_array());
    REQUIRE(arr.size() == 4);
    CHECK(arr[0] == json{{"type", "PLA"}});
    CHECK(arr[1] == branded);
    CHECK(arr[2] == json{{"type", "ABS"}});
    CHECK(arr[3] == json{{"type", "TPU"}});
}

// MaterialSettingsManager::{set,get,clear}_preset_filament

struct PresetFilamentFixture : HelixTestFixture {
    PresetFilamentFixture() {
        TestAccess::reset(MaterialSettingsManager::instance());
        Config* config = Config::get_instance();
        config->get_json("/preset_materials") =
            nlohmann::json::array({"PLA", "PETG", "ABS", "TPU"});
    }
    ~PresetFilamentFixture() override {
        TestAccess::reset(MaterialSettingsManager::instance());
    }
};

TEST_CASE_METHOD(PresetFilamentFixture,
                 "preset filament round-trips until a plain material replaces it",
                 "[material_settings]") {
    auto& mgr = MaterialSettingsManager::instance();
    mgr.init();
    helix::printer::EffectiveFilament ef;
    ef.id = "orca_test_pla";
    ef.brand = "Bambu Lab";
    ef.name = "PLA Matte";
    ef.type = "PLA";
    ef.nozzle_recommended = 220;
    ef.bed_temp = 55;

    mgr.set_preset_filament(1, ef);
    const auto got = mgr.get_preset_filament(1);
    REQUIRE(got.has_value());
    CHECK(got->filament_id == "orca_test_pla");
    CHECK(got->brand == "Bambu Lab");
    CHECK(got->nozzle == 220);
    CHECK(got->bed == 55);
    // type kept in lockstep, slot 0 stays generic
    CHECK(mgr.get_preset_materials()[1] == "PLA");
    CHECK_FALSE(mgr.get_preset_filament(0).has_value());

    mgr.set_preset_material(1, "ABS"); // a plain type swap reverts to generic
    CHECK_FALSE(mgr.get_preset_filament(1).has_value());
    CHECK(mgr.get_preset_materials()[1] == "ABS");
}

TEST_CASE_METHOD(PresetFilamentFixture, "load tolerates legacy bare-string preset_materials",
                 "[material_settings]") {
    // Defensive: if /preset_materials still holds bare strings (pre-migration or hand-edit),
    // load must treat each string as {type: string}, not crash.
    Config* config = Config::get_instance();
    config->get_json("/preset_materials") = nlohmann::json::array({"PLA", "PETG", "ABS", "TPU"});
    auto& mgr = MaterialSettingsManager::instance();
    mgr.init();
    REQUIRE(mgr.get_preset_materials()[0] == "PLA");
    REQUIRE(mgr.get_preset_materials()[3] == "TPU");
    for (int i = 0; i < 4; ++i)
        REQUIRE_FALSE(mgr.get_preset_filament(i).has_value());
}
