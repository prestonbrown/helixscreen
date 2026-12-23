// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Every surface that offers preset materials reads them from the user's slots.

#include "ui_ams_environment_overlay.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "core/observer_factory.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "material_settings_manager.h"
#include "preheat_widget.h"
#include "preset_materials.h"
#include "settings_manager.h"
#include "temperature_controller.h"

#include <array>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::HeaterType;
using helix::MaterialSettingsManager;
using helix::PreheatWidget;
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

// Chamber presets are a fixed enclosure ladder: the filament database gives most
// materials no chamber temperature, which would duplicate "Off".
TEST_CASE_METHOD(HelixTestFixture, "Chamber presets do not follow the material",
                 "[presets][chamber]") {
    PresetSlotGuard guard;
    const auto before = helix::compute_heater_presets(HeaterType::Chamber);
    CHECK(before.off == 0);
    CHECK(before.material[0] > 0);
    PresetSlotGuard::assign(0, "ASA");
    PresetSlotGuard::assign(1, "PC");
    CHECK(helix::compute_heater_presets(HeaterType::Chamber).material == before.material);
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

TEST_CASE_METHOD(HelixTestFixture,
                 "A branded slot takes its material's temperature where the product has none",
                 "[presets][branded]") {
    PresetSlotGuard guard;
    const auto pla = filament::find_material("PLA");
    const auto asa = filament::find_material("ASA");
    REQUIRE(pla.has_value());
    REQUIRE(asa.has_value());
    struct Row {
        const char* type;
        int nozzle;
        int bed;
        int chamber;
        bool chamber_set; ///< false: chamber holds a resolved default, not the product's
        int want_nozzle;
        int want_bed;
        std::optional<int> want_chamber;
    };
    const int own = asa->chamber_temp_c + 7;
    const Row rows[] = {
        {"PLA", 0, 71, 0, false, pla->nozzle_recommended(), 71, std::nullopt},
        {"PLA", 237, 0, 0, false, 237, pla->bed_temp, std::nullopt},
        {"ASA", 250, 100, own, true, 250, 100, own},
        {"ASA", 250, 100, 99, false, 250, 100, asa->chamber_temp_c},
    };
    auto& mgr = MaterialSettingsManager::instance();
    for (const Row& row : rows) {
        CAPTURE(row.type, row.nozzle, row.bed, row.chamber);
        helix::printer::EffectiveFilament ef;
        ef.id = "test:product";
        ef.brand = "Test Brand";
        ef.name = "Product";
        ef.type = row.type;
        ef.nozzle_recommended = row.nozzle;
        ef.bed_temp = row.bed;
        ef.chamber_temp_c = row.chamber;
        ef.chamber_set = row.chamber_set;
        mgr.set_preset_filament(0, ef);
        REQUIRE(mgr.get_preset_filament(0)->is_branded());
        const auto temps = presets::slot_temps(0);
        REQUIRE(temps.has_value());
        CHECK(temps->nozzle == row.want_nozzle);
        CHECK(temps->bed == row.want_bed);
        if (row.want_chamber) {
            CHECK(temps->chamber == *row.want_chamber);
        }
        mgr.clear_preset_filament(0);
    }
}
