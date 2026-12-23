// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_environment_overlay.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/material_settings_manager_test_access.h"
#include "config.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "material_settings_manager.h"
#include "preheat_widget.h"
#include "preset_materials.h"
#include "settings_manager.h"
#include "temperature_controller.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using helix::HeaterType;
using helix::MaterialSettingsManager;
using helix::PreheatWidget;
using namespace helix;

// Every surface that offers preset materials reads them from the user's slots.

namespace presets = helix::presets;

namespace {

/// Reassigns preset slots for the duration of a test and restores the defaults
/// afterwards, so slot reassignment can't leak into other tests.
struct PresetSlotGuard {
    PresetSlotGuard() {
        MaterialSettingsManager::instance().init();
        // Preset slots are process-global and persisted, and test order is random.
        MaterialSettingsManager::instance().reset_preset_materials();
    }
    ~PresetSlotGuard() {
        MaterialSettingsManager::instance().reset_preset_materials();
    }
    static void assign(int slot, const std::string& material) {
        MaterialSettingsManager::instance().set_preset_material(slot, material);
    }
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "Every preset surface follows the reassigned slots",
                 "[presets][preheat][temp_panel][ams]") {
    PresetSlotGuard guard;
    REQUIRE(presets::name(0) == "PLA");

    // Every slot away from its default, so a hardcoded list cannot match.
    const std::array<const char*, presets::kPresetCount> reassigned{"ASA", "PC", "PA", "PETG-CF"};
    for (int i = 0; i < presets::kPresetCount; ++i) {
        PresetSlotGuard::assign(i, reassigned[static_cast<size_t>(i)]);
    }

    // The data layer covers every slot, however many buttons a screen has room for.
    const auto nozzle = helix::compute_heater_presets(HeaterType::Nozzle);
    const auto bed = helix::compute_heater_presets(HeaterType::Bed);
    const auto fallback = helix::ui::AmsEnvironmentOverlay::fallback_comfort_materials();
    CHECK(nozzle.off == 0);
    REQUIRE(nozzle.material.size() == static_cast<size_t>(presets::kPresetCount));
    REQUIRE(fallback.size() == static_cast<size_t>(presets::kPresetCount));

    for (int i = 0; i < presets::kPresetCount; ++i) {
        const auto slot = static_cast<size_t>(i);
        const std::string expected = reassigned[slot];
        CAPTURE(expected);
        const auto mat = filament::find_material(expected);
        REQUIRE(mat.has_value());

        CHECK(presets::name(i) == expected);
        CHECK(presets::display_label(i) == expected);
        CHECK(fallback[slot] == expected);
        CHECK(nozzle.material[slot] == mat->nozzle_recommended());
        CHECK(bed.material[slot] == mat->bed_temp);

        const auto t = PreheatWidget::targets_for_slot(i);
        CHECK(t.nozzle == mat->nozzle_recommended());
        CHECK(t.bed == mat->bed_temp);
        // Narrow is the bare name; wide adds the temperatures it will apply.
        CHECK(PreheatWidget::label_for_slot(i, /*heaters_active=*/false, 200) == expected);
        const std::string wide = PreheatWidget::label_for_slot(i, false, 400);
        CHECK(wide.find(expected) != std::string::npos);
        CHECK(wide.find(std::to_string(t.nozzle)) != std::string::npos);
        CHECK(wide.find(std::to_string(t.bed)) != std::string::npos);
    }
}

// ABS and ASA share a nozzle range and compat group, so the unbranded ABS
// button stands for both. The material key stays "ABS" for temps and compat.
TEST_CASE_METHOD(HelixTestFixture, "Unbranded ABS preset displays ABS/ASA",
                 "[presets][preset_label]") {
    PresetSlotGuard guard;

    SECTION("default slot 2 is ABS and reads ABS/ASA") {
        REQUIRE(presets::name(2) == "ABS");
        REQUIRE(presets::display_label(2) == "ABS/ASA");
        CHECK(presets::slot_for_material("ASA") == 2);
        CHECK(presets::name(presets::slot_for_material("CR-PETG")) == "PETG");
        CHECK(presets::name(presets::slot_for_material("PETG-CF")) == "PETG");
        CHECK(presets::slot_for_material("PET-CF") == -1);
        CHECK(presets::slot_for_material("Mystery") == -1);
    }

    SECTION("a branded ABS slot keeps its brand and plain material") {
        helix::printer::EffectiveFilament ef;
        ef.id = "test_abs";
        ef.brand = "Polymaker";
        ef.name = "PolyLite ABS";
        ef.type = "ABS";
        ef.nozzle_recommended = 250;
        ef.bed_temp = 100;
        MaterialSettingsManager::instance().set_preset_filament(2, ef);
        REQUIRE(presets::name(2) == "ABS");
        REQUIRE(presets::display_label(2) == "Polymaker ABS");
    }

    SECTION("an ASA slot reads ASA") {
        PresetSlotGuard::assign(2, "ASA");
        REQUIRE(presets::display_label(2) == "ASA");
    }
}

// The preset button label promises only what the preset will send.

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Preset temperature label shows the bed only while presets heat the bed",
                 "[presets][settings]") {
    PresetSlotGuard guard;
    auto& sm = helix::SettingsManager::instance();
    sm.init_subjects();
    presets::init_subjects();
    const bool saved = sm.get_material_presets_heat_bed_and_chamber();

    auto pla = filament::find_material("PLA");
    REQUIRE(pla.has_value());
    const std::string nozzle = std::to_string(pla->nozzle_recommended());
    const std::string bed = std::to_string(pla->bed_temp);
    REQUIRE(nozzle.find(bed) == std::string::npos);
    REQUIRE(bed.find(nozzle) == std::string::npos);

    auto* subject = lv_xml_get_subject(nullptr, "preset_material_0_temps");
    REQUIRE(subject != nullptr);
    REQUIRE(presets::name(0) == "PLA");

    SECTION("the bound subject updates when the setting is toggled") {
        sm.set_material_presets_heat_bed_and_chamber(true);
        REQUIRE(std::string(lv_subject_get_string(subject)).find(bed) != std::string::npos);

        sm.set_material_presets_heat_bed_and_chamber(false);
        const std::string off = lv_subject_get_string(subject);
        CHECK(off.find(nozzle) != std::string::npos);
        CHECK(off.find(bed) == std::string::npos);

        sm.set_material_presets_heat_bed_and_chamber(true);
        CHECK(std::string(lv_subject_get_string(subject)).find(bed) != std::string::npos);
    }

    SECTION("the bound subject still follows the setting once its subjects are rebuilt") {
        sm.set_material_presets_heat_bed_and_chamber(true);
        sm.deinit_subjects();
        sm.init_subjects();
        presets::init_subjects();

        sm.set_material_presets_heat_bed_and_chamber(false);
        CHECK(std::string(lv_subject_get_string(subject)).find(bed) == std::string::npos);
        sm.set_material_presets_heat_bed_and_chamber(true);
        CHECK(std::string(lv_subject_get_string(subject)).find(bed) != std::string::npos);
    }
    sm.set_material_presets_heat_bed_and_chamber(saved);
}

// /preset_materials holds one object per quick-material slot: the v18 to v19
// migration from strings, and MaterialSettingsManager's per-slot filament. The
// migration runs through the public Config::init() path, in a sandboxed
// HELIX_CONFIG_DIR.

namespace fs = std::filesystem;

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
