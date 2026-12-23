// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_panel_chamber.cpp
 * @brief FilamentPanel's chamber heater is the one PrinterState resolved, the
 *        same heater TemperatureController sends to.
 *
 * Cool Down's default gcode and a material's chamber target are where the panel
 * asks whether the printer has a chamber heater. The rule itself is pinned in
 * test_chamber_heater_assignment.cpp.
 */

#include "ui_panel_filament.h"
#include "ui_temperature_utils.h"

#include "../../include/moonraker_client_mock.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "ams_state.h"
#include "config.h"
#include "filament_database.h"
#include "moonraker_api.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "tool_state.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using TA = helix::ui::FilamentPanelTestAccess;

namespace {

/// Discovery lands with these objects under this chamber heater assignment.
void discover(helix::PrinterState& state, MoonrakerClientMock& client,
              const char* heater_assignment, const std::vector<const char*>& objects) {
    helix::SettingsManager::instance().set_chamber_heater_assignment(heater_assignment);
    helix::PrinterDiscovery hw;
    nlohmann::json list = nlohmann::json::array();
    for (const char* object : objects) {
        list.push_back(object);
    }
    hw.parse_objects(list);
    state.set_hardware(std::move(hw));
    state.set_klippy_state_sync(helix::KlippyState::READY);
    client.clear_gcode_script_history();
}

bool sent(const MoonrakerClientMock& client, const std::string& fragment) {
    for (const auto& gcode : client.gcode_script_history()) {
        if (gcode.find(fragment) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// A FilamentPanel over a mock printer, so the gcode Cool Down sends is observable.
struct ChamberPanelHarness {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    std::unique_ptr<FilamentPanel> panel;

    ChamberPanelHarness() {
        ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);
        state.init_subjects(false);
        panel = std::make_unique<FilamentPanel>(state, &api);
        panel->init_subjects();
    }

    ~ChamberPanelHarness() {
        panel.reset();
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        helix::SettingsManager::instance().set_chamber_heater_assignment("auto");
    }
};

/// A FilamentPanel with the REAL shipped presets/k2.json applied to a real
/// Config, so Cool Down's gcode reflects the preset's persisted
/// default_macros.cooldown the way an installed printer's does, not just
/// FilamentPanel's own in-memory fallback.
struct K2PresetCooldownHarness {
    helix::Config config;
    std::string temp_dir;
    std::string saved_config_dir_;
    std::string saved_data_dir_;
    bool had_config_dir_ = false;
    bool had_data_dir_ = false;
    helix::Config* saved_instance_ = nullptr;

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    std::unique_ptr<FilamentPanel> panel;

    K2PresetCooldownHarness() {
        namespace fs = std::filesystem;
        temp_dir =
            (fs::temp_directory_path() / ("test_k2_cooldown_" + std::to_string(getpid()))).string();
        fs::create_directories(temp_dir + "/presets");

        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        if (const char* prev = std::getenv("HELIX_DATA_DIR")) {
            saved_data_dir_ = prev;
            had_data_dir_ = true;
        }
        setenv("HELIX_CONFIG_DIR", temp_dir.c_str(), 1);
        setenv("HELIX_DATA_DIR", temp_dir.c_str(), 1);

        fs::path shipped = fs::current_path() / "assets" / "config" / "presets" / "k2.json";
        INFO("reading " << shipped.string() << " (tests must run from the repo root)");
        REQUIRE(fs::exists(shipped));
        std::error_code ec;
        fs::copy_file(shipped, fs::path(temp_dir) / "presets" / "k2.json",
                      fs::copy_options::overwrite_existing, ec);
        REQUIRE_FALSE(ec);

        helix::ConfigTestAccess::path(config) = temp_dir + "/settings.json";
        helix::ConfigTestAccess::active_printer_id(config) = "default";
        helix::ConfigTestAccess::data(config) = {
            {"active_printer_id", "default"},
            {"printers",
             {{"default", {{"moonraker_host", "127.0.0.1"}, {"wizard_completed", false}}}}}};

        REQUIRE(config.apply_preset_file("k2"));

        saved_instance_ = helix::ConfigTestAccess::instance_ref();
        helix::ConfigTestAccess::instance_ref() = &config;

        ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);
        state.init_subjects(false);
        panel = std::make_unique<FilamentPanel>(state, &api);
        panel->init_subjects();
    }

    ~K2PresetCooldownHarness() {
        panel.reset();
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        helix::SettingsManager::instance().set_chamber_heater_assignment("auto");

        helix::ConfigTestAccess::instance_ref() = saved_instance_;

        namespace fs = std::filesystem;
        fs::remove_all(temp_dir);
        if (had_config_dir_) {
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_CONFIG_DIR");
        }
        if (had_data_dir_) {
            setenv("HELIX_DATA_DIR", saved_data_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_DATA_DIR");
        }
    }
};

/// The first preset slot whose material asks for a heated chamber.
int first_slot_with_chamber_temp() {
    for (int slot = 0; slot < helix::presets::kPresetCount; ++slot) {
        auto material = filament::find_material(helix::presets::name(slot));
        if (material && material->chamber_temp_c > 0) {
            return slot;
        }
    }
    return -1;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Cool Down and a material's chamber target use the heater PrinterState resolved",
                 "[filament][chamber]") {
    const int slot = first_slot_with_chamber_temp();
    REQUIRE(slot >= 0);
    const auto material = filament::find_material(helix::presets::name(slot));
    REQUIRE(material);
    struct Row {
        const char* assignment;
        const char* object;
        const char* heater;
        bool used;
    };
    const Row row = GENERATE(values<Row>({
        // An assigned heater no chamber keyword names.
        {"heater_generic ptc_heater", "heater_generic ptc_heater", "ptc_heater", true},
        // Never a heater the printer is set not to use.
        {"none", "heater_generic chamber", "chamber", false},
    }));
    CAPTURE(row.assignment);
    ChamberPanelHarness h;
    discover(h.state, h.client, row.assignment, {row.object, "extruder", "heater_bed"});

    TA::handle_cooldown(*h.panel);
    REQUIRE(sent(h.client, "HEATER=heater_bed TARGET=0"));
    CHECK(sent(h.client, std::string("HEATER=") + row.heater + " TARGET=0") == row.used);

    h.panel->set_material(slot);
    int nozzle_target = 0;
    h.panel->get_temp(nullptr, &nozzle_target);
    REQUIRE(nozzle_target == material->nozzle_recommended());
    CHECK(TA::chamber_target(*h.panel) ==
          (row.used ? helix::temperature_rules::degrees_to_deci(material->chamber_temp_c) : 0));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Cool Down under the shared k2 preset heats down only what the printer has",
                 "[filament][chamber][presets]") {
    struct Row {
        const char* name;
        std::vector<const char*> objects;
        const char* saved_macro; ///< a user edit made after the preset installed
        std::vector<const char*> sent_lines;
        const char* never;
    };
    const Row row = GENERATE(values<Row>({
        // Base K2: chamber_fan is its only chamber object (docs/devel/CHAMBER_HEATER.md).
        {"base K2",
         {"temperature_fan chamber_fan", "temperature_sensor chamber_temp", "extruder",
          "heater_bed"},
         nullptr,
         {"HEATER=extruder TARGET=0", "HEATER=heater_bed TARGET=0"},
         "chamber_heater"},
        {"K2 Plus",
         {"heater_generic chamber_heater", "extruder", "heater_bed"},
         nullptr,
         {"HEATER=extruder TARGET=0", "HEATER=heater_bed TARGET=0",
          "HEATER=chamber_heater TARGET=0"},
         nullptr},
        {"user's own macro",
         {"heater_generic chamber_heater", "extruder", "heater_bed"},
         "MY_CUSTOM_COOLDOWN_MACRO",
         {"MY_CUSTOM_COOLDOWN_MACRO"},
         "HEATER="},
    }));
    CAPTURE(row.name);
    K2PresetCooldownHarness h;
    if (row.saved_macro) {
        helix::ConfigTestAccess::data(
            h.config)["printers"]["default"]["default_macros"]["cooldown"] = row.saved_macro;
    }
    discover(h.state, h.client, "auto", row.objects);
    TA::handle_cooldown(*h.panel);

    for (const char* line : row.sent_lines) {
        CAPTURE(line);
        CHECK(sent(h.client, line));
    }
    if (row.never)
        CHECK_FALSE(sent(h.client, row.never));
}
