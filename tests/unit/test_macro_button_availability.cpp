// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A configured macro button is usable only if the printer defines the macro. Printer presets seed
// /standard_macros/<slot> from a template machine, so a tap could otherwise only be rejected.

#include "ui_panel_controls.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/controls_panel_subjects.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_op_dispatch.h"
#include "led/led_controller.h"
#include "printer_discovery.h"
#include "standard_macros.h"
#include "temperature_sensor_manager.h"
#include "tool_state.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

namespace {

/// Build a PrinterDiscovery whose macro list is exactly `macros`.
helix::PrinterDiscovery discovery_with(const std::vector<std::string>& macros) {
    helix::PrinterDiscovery hw;
    json objects = json::array({"extruder", "heater_bed"});
    for (const auto& m : macros) {
        objects.push_back("gcode_macro " + m);
    }
    hw.parse_objects(objects);
    return hw;
}

/// Point a slot at `macro` the way Settings > Macro Buttons persists it.
void configure_slot(const std::string& slot_name, const std::string& macro) {
    helix::Config::get_instance()->set<std::string>("/standard_macros/" + slot_name, macro);
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "A configured macro is used only when the printer defines it",
                 "[standard_macros][macro_availability][filament]") {
    using helix::ui::FilamentTier;
    struct Row {
        const char* name;
        const char* slot_key;
        StandardMacroSlot slot;
        const char* configured;
        std::vector<std::string> printer;
        bool missing;
        const char* used; ///< "": the slot is empty
        MacroSource source;
        // Load slot only: a filament system present, and the tier its load takes.
        bool filament_system;
        std::optional<FilamentTier> load_tier;
    };
    using S = StandardMacroSlot;
    const Row rows[] = {
        {"defined",
         "clean_nozzle",
         S::CleanNozzle,
         "MY_WIPE",
         {"MY_WIPE"},
         false,
         "MY_WIPE",
         MacroSource::CONFIGURED,
         false,
         std::nullopt},
        // A preset seeded from another machine names a macro this Klipper never had.
        {"lacked, nothing to fall back to",
         "clean_nozzle",
         S::CleanNozzle,
         "CLEAR_NOZZLE",
         {"PRINT_START", "PRINT_END", "G32"},
         true,
         "",
         MacroSource::NONE,
         false,
         std::nullopt},
        {"lacked, a detected one",
         "clean_nozzle",
         S::CleanNozzle,
         "CLEAR_NOZZLE",
         {"CLEAN_NOZZLE"},
         true,
         "CLEAN_NOZZLE",
         MacroSource::DETECTED,
         false,
         std::nullopt},
        // A configured macro outranks every load tier, so a phantom one would dead-end them.
        {"lacked Load macro",
         "load_filament",
         S::LoadFilament,
         "LOAD_FILAMENT",
         {"PRINT_START"},
         true,
         "",
         MacroSource::NONE,
         false,
         FilamentTier::RawGcode},
        {"defined Load macro",
         "load_filament",
         S::LoadFilament,
         "LOAD_FILAMENT",
         {"LOAD_FILAMENT"},
         false,
         "LOAD_FILAMENT",
         MacroSource::CONFIGURED,
         true,
         FilamentTier::Macro},
    };
    auto& macros = StandardMacros::instance();
    for (const auto& row : rows) {
        INFO(row.name);
        configure_slot(row.slot_key, row.configured);
        macros.reset();
        macros.init(discovery_with(row.printer));

        const auto& info = macros.get(row.slot);
        CHECK(info.has_missing_macro() == row.missing);
        // Still remembered, so the UI can name it and save_to_config() keeps it.
        CHECK(info.requested_macro() == row.configured);
        CHECK(info.is_empty() == std::string(row.used).empty());
        CHECK(info.get_macro() == row.used);
        CHECK(info.get_source() == row.source);
        if (row.load_tier) {
            helix::ui::BackendCaps caps;
            caps.present = row.filament_system;
            caps.requires_slot_selection_for_load = row.filament_system;
            const auto plan =
                helix::ui::plan_load(helix::AmsSystemInfo{}, caps, -1, !info.is_empty(),
                                     info.get_source() == MacroSource::CONFIGURED);
            CHECK(plan.tier == *row.load_tier);
        }
    }
}

TEST_CASE_METHOD(HelixTestFixture, "Demoted macro survives a save of another slot",
                 "[standard_macros][macro_availability]") {
    // save_to_config() writes every slot. Persisting the resolved value instead
    // of the requested one would delete the user's clean_nozzle assignment the
    // first time they touched any other slot.
    configure_slot("clean_nozzle", "CLEAR_NOZZLE");

    auto& macros = StandardMacros::instance();
    macros.reset();
    auto hw = discovery_with({"PURGE"});
    macros.init(hw);
    REQUIRE(macros.get(StandardMacroSlot::CleanNozzle).has_missing_macro());

    macros.set_macro(StandardMacroSlot::Purge, "PURGE");

    REQUIRE(helix::Config::get_instance()->get<std::string>("/standard_macros/clean_nozzle", "") ==
            "CLEAR_NOZZLE");
}

namespace {

/// Builds the real Controls panel from XML so the assertions land on the
/// widget's own state, i.e. on the XML bindings as well as the C++ subjects.
class ControlsMacroFixture : public LVGLUITestFixture {
  public:
    ControlsMacroFixture() : panel(helix::test::init_controls_panel_subjects(state()), nullptr) {}

    ~ControlsMacroFixture() override {
        if (panel_obj) {
            panel.on_deactivate(DeactivateReason::NavigateAway);
            lv_obj_delete(panel_obj);
            panel_obj = nullptr;
        }
        helix::ui::UpdateQueue::instance().drain();
        panel.deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Re-run printer discovery with exactly `macros` defined.
    void connect_printer_with(const std::vector<std::string>& macros) {
        auto hw = discovery_with(macros);
        StandardMacros::instance().init(hw);
        settle();
    }

    void build_and_activate() {
        StandardMacros::instance().init_subjects(true);
        panel.init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        lv_obj_update_layout(test_screen());
        process_lvgl(20);
        panel.on_activate();
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    lv_obj_t* macro_button(const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(panel_obj, name);
        REQUIRE(btn != nullptr);
        return btn;
    }

    static bool hidden(lv_obj_t* o) {
        return lv_obj_is_hidden(o);
    }
    static bool disabled(lv_obj_t* o) {
        return lv_obj_has_state(o, LV_STATE_DISABLED);
    }

    ControlsPanel panel;
    lv_obj_t* panel_obj = nullptr;
};

} // namespace

TEST_CASE_METHOD(ControlsMacroFixture, "Quick macro button the printer lacks still shows",
                 "[ui_integration][controls][macro_availability]") {
    configure_slot("clean_nozzle", "CLEAR_NOZZLE");
    StandardMacros::instance().reset();
    connect_printer_with({"PRINT_START"});
    build_and_activate();
    CHECK_FALSE(hidden(macro_button("btn_macro_1")));
    CHECK(disabled(macro_button("btn_macro_1")));
}

TEST_CASE_METHOD(ControlsMacroFixture,
                 "Quick macro button state follows a mid-session macro list change",
                 "[ui_integration][controls][macro_availability][reactive]") {
    configure_slot("clean_nozzle", "CLEAR_NOZZLE");
    StandardMacros::instance().reset();
    connect_printer_with({"CLEAR_NOZZLE"});

    build_and_activate();

    lv_obj_t* btn = macro_button("btn_macro_1");
    REQUIRE_FALSE(disabled(btn));
    CHECK_FALSE(hidden(btn));

    // Klipper restarts without the macro. The panel is still on screen and is
    // never rebuilt or reactivated — only discovery re-runs.
    connect_printer_with({"PRINT_START"});
    CHECK(disabled(btn));
    CHECK_FALSE(hidden(btn));

    // ...and back again.
    connect_printer_with({"CLEAR_NOZZLE"});
    CHECK_FALSE(disabled(btn));
}
