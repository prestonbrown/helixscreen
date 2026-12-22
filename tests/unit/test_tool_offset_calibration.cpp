// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_offset_calibration.cpp
 * @brief Tests for the automatic tool offset calibration module.
 *
 * helix::tool_offset_calibration names each firmware's procedure and command.
 */

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "lvgl.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "snapmaker_nozzle_offset.h"
#include "system_settings_manager.h"
#include "tool_offset_calibration.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
namespace cal = helix::tool_offset_calibration;

namespace {

PrinterDiscovery printer_with(std::initializer_list<const char*> extra) {
    json objects = json::array({"gcode_move", "toolhead", "extruder"});
    for (const char* o : extra) {
        objects.push_back(o);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A klipper-toolchanger with the example config's calibration macro.
PrinterDiscovery calibrating_toolchanger() {
    return printer_with({"toolchanger", "tool T0", "tool T1", "tool T2",
                         "gcode_macro CALIBRATE_TOOL_OFFSETS", "tools_calibrate"});
}

/// A Snapmaker U1, whose firmware ships the per-head offset calibration macros.
PrinterDiscovery snapmaker_u1() {
    json objects = json::array({"gcode_move", "toolhead", "extruder",
                                "gcode_macro _EXTRUDER_OFFSET_ACTION_PRESTART",
                                "gcode_macro _EXTRUDER_OFFSET_ACTION_EXIT"});
    for (int t = 0; t < 4; ++t) {
        for (const char* step :
             {"HEAT", "AUTO_CLEAN", "MANUAL_CLEAN", "WAIT_COOL", "PROBE_CALIBRATE"}) {
            objects.push_back(std::string("gcode_macro _EXTRUDER_OFFSET_ACTION_") + step + "_T" +
                              std::to_string(t));
        }
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A Creator 5 Pro on Z-Mod: zmod_color plus the carriage grab buttons, and no
/// klipper-toolchanger.
PrinterDiscovery zmod_c5(bool with_calibrate_macro) {
    json objects = json::array({"gcode_move", "toolhead", "extruder", "extruder1", "extruder2",
                                "extruder3", "zmod", "zmod_color"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    if (with_calibrate_macro) {
        objects.push_back("gcode_macro CALIBRATE_EXTRUDERS");
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A Creator 5 Pro on OpenCreator: Kalico's creator5_toolchanger extra with
/// AFC standalone owning the heads ([AFC_Toolchanger Tools] and four
/// [AFC_extruder extruder<N>] lanes, opencreator-fs
/// fs/usr/data/config/printer.afc-standalone.cfg), the stock dock and grab
/// buttons (printer.base.cfg), and printer.creator5.cfg's
/// C5_CALIBRATE_OFFSETS. No klipper-toolchanger and no zmod_color.
PrinterDiscovery opencreator_c5(bool with_calibrate_macro, bool with_afc_changer) {
    json objects = json::array({"gcode_move", "toolhead", "extruder", "extruder1", "extruder2",
                                "extruder3", "creator5_toolchanger", "AFC"});
    if (with_afc_changer) {
        objects.push_back("AFC_Toolchanger Tools");
    }
    for (int i = 0; i < 4; ++i) {
        objects.push_back("AFC_extruder extruder" + std::to_string(i));
        objects.push_back("AFC_lane extruder" + std::to_string(i));
        objects.push_back("filament_switch_sensor extruder" + std::to_string(i) + "_tool_start");
    }
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    if (with_calibrate_macro) {
        objects.push_back("gcode_macro C5_CALIBRATE_OFFSETS");
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

PrinterDiscovery indx_printer(bool manual_seat) {
    json objects = json::array({"gcode_move", "toolhead", "extruder", "indx", "save_variables",
                                "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
                                "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"});
    if (manual_seat) {
        objects.push_back("gcode_macro MANUAL_TOOL_SEAT");
        objects.push_back("gcode_macro MANUAL_TOOL_REMOVE");
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

} // namespace

TEST_CASE("tool offset calibration: each printer's procedure, command and description",
          "[tool_offset_cal]") {
    using Kind = cal::ProcedureKind;
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        Kind kind;
        std::string command; ///< gcode, or the flow id of a guided flow
        const char* description = nullptr;
    };
    const auto afc_changer = [](std::initializer_list<const char*> extra) {
        json objects =
            json::array({"gcode_move", "toolhead", "extruder", "extruder1", "AFC",
                         "AFC_Toolchanger Tools", "AFC_extruder extruder0",
                         "AFC_extruder extruder1", "AFC_lane extruder0", "AFC_lane extruder1"});
        for (const char* o : extra) {
            objects.push_back(o);
        }
        PrinterDiscovery hw;
        hw.parse_objects(objects);
        return hw;
    };
    const char* measure = "Measure every tool's XYZ offset automatically";
    const char* panel = "CALIBRATE_TOOL_OFFSETS";
    const Row rows[] = {
        {"klipper-toolchanger with the macro", calibrating_toolchanger(), Kind::Panel, panel,
         measure},
        // Klipper uppercases the command alias whatever case the section uses.
        {"macro spelled in mixed case",
         printer_with({"toolchanger", "tool T0", "tool T1", "gcode_macro Calibrate_Tool_Offsets"}),
         Kind::Panel, panel},
        {"changer without the macro", printer_with({"toolchanger", "tool T0", "tool T1"}),
         Kind::None, ""},
        {"macro without a changer", printer_with({"gcode_macro CALIBRATE_TOOL_OFFSETS"}),
         Kind::None, ""},
        {"bare printer", printer_with({}), Kind::None, ""},
        {"Snapmaker U1", snapmaker_u1(), Kind::GuidedFlow,
         helix::snapmaker::nozzle_offset::kGuidedFlowId, measure},
        // The panel never runs a prompt-only macro: its rpc answers before the run.
        {"Z-Mod Creator 5", zmod_c5(true), Kind::PrinterPrompt, "CALIBRATE_EXTRUDERS"},
        {"Z-Mod Creator 5 without the macro", zmod_c5(false), Kind::None, ""},
        {"AD5X on Z-Mod has no carriage",
         printer_with({"zmod", "zmod_color", "gcode_macro CALIBRATE_EXTRUDERS"}), Kind::None, ""},
        {"OpenCreator Creator 5", opencreator_c5(true, true), Kind::PrinterPrompt,
         "C5_CALIBRATE_OFFSETS"},
        {"OpenCreator without the macro", opencreator_c5(false, true), Kind::None, ""},
        {"AFC lanes with no Toolchanger unit", opencreator_c5(true, false), Kind::None, ""},
        {"OpenCreator macro alone", printer_with({"gcode_macro C5_CALIBRATE_OFFSETS"}), Kind::None,
         ""},
        {"OpenCreator's wizard over a Z-Mod name",
         afc_changer({"gcode_macro C5_CALIBRATE_OFFSETS", "gcode_macro CALIBRATE_EXTRUDERS"}),
         Kind::PrinterPrompt, "C5_CALIBRATE_OFFSETS"},
        {"AFC toolchanger with no macro", afc_changer({}), Kind::None, ""},
        {"AFC toolchanger with Z-Mod's macro", afc_changer({"gcode_macro CALIBRATE_EXTRUDERS"}),
         Kind::None, ""},
        {"AFC toolchanger with the panel macro",
         afc_changer({"gcode_macro CALIBRATE_TOOL_OFFSETS"}), Kind::None, ""},
        // The blocking macro reports its results and the prompt reports nothing.
        {"panel macro beside a firmware prompt",
         printer_with({"zmod_color", "gcode_button extruder_grab1", "toolchanger", "tool T0",
                       "tool T1", "gcode_macro CALIBRATE_EXTRUDERS",
                       "gcode_macro CALIBRATE_TOOL_OFFSETS"}),
         Kind::Panel, panel},
        {"INDX seating a tool by hand", indx_printer(true), Kind::GuidedFlow, "indx_seat_by_hand",
         "Seat a tool by hand for the first Z home"},
        {"INDX without the seat macros", indx_printer(false), Kind::None, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const cal::Procedure p = cal::resolve_procedure(row.hw);
        CHECK(p.kind == row.kind);
        CHECK(cal::supported(row.hw) == (row.kind != Kind::None));
        CHECK(p.gcode == (row.kind == Kind::GuidedFlow ? std::string{} : row.command));
        CHECK(p.flow_id == (row.kind == Kind::GuidedFlow ? row.command : std::string{}));
        if (row.description) {
            CHECK(std::string(p.entry_description) == row.description);
        }
    }
}

TEST_CASE("tool offset calibration: Z-Mod's prompt flags the heads left out of a run",
          "[tool_offset_cal]") {
    // CALIBRATE_EXTRUDERS defaults T0..T3 to 1 and hands its parameters to
    // _T_CALIBRATE_EXTRUDERS, which skips a head flagged 0.
    const cal::Procedure p = cal::resolve_procedure(zmod_c5(/*with_calibrate_macro=*/true));
    CHECK(p.subset_heads == 4);
    CHECK(cal::subset_gcode(p, {0, 2}) == "CALIBRATE_EXTRUDERS T0=1 T1=0 T2=1 T3=0");
    CHECK(cal::subset_gcode(p, {3}) == "CALIBRATE_EXTRUDERS T0=0 T1=0 T2=0 T3=1");
    // Order, duplicates and numbers past the flagged heads change nothing.
    CHECK(cal::subset_gcode(p, {2, 0, 2, 7, -1}) == "CALIBRATE_EXTRUDERS T0=1 T1=0 T2=1 T3=0");
    // Every head is the macro's own default: the bare macro.
    CHECK(cal::subset_gcode(p, {0, 1, 2, 3}) == "CALIBRATE_EXTRUDERS");
    // No head is no run.
    CHECK(cal::subset_gcode(p, {}).empty());
    CHECK(cal::subset_gcode(p, {9}).empty());
}

TEST_CASE("tool offset calibration: a procedure without head flags always runs every head",
          "[tool_offset_cal]") {
    // OpenCreator's wizard picks its own tool; klipper-toolchanger's and VRTX's
    // macros take no head list.
    const cal::Procedure wizard = cal::resolve_procedure(
        opencreator_c5(/*with_calibrate_macro=*/true, /*with_afc_changer=*/true));
    CHECK(wizard.subset_heads == 0);
    CHECK(cal::subset_gcode(wizard, {1}) == "C5_CALIBRATE_OFFSETS");

    const cal::Procedure panel = cal::resolve_procedure(calibrating_toolchanger());
    CHECK(panel.subset_heads == 0);
    CHECK(cal::subset_gcode(panel, {0}) == "CALIBRATE_TOOL_OFFSETS");
}

TEST_CASE("tool offset calibration: the Advanced row's description follows the language",
          "[tool_offset_cal][i18n]") {
    lv_init_safe();
    helix::PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(true);
    state.set_hardware(indx_printer(true));
    helix::ui::UpdateQueue::instance().drain();

    lv_subject_t* text = lv_xml_get_subject(nullptr, "printer_tool_offset_cal_description");
    REQUIRE(text != nullptr);
    CHECK(std::string(lv_subject_get_string(text)) == "Seat a tool by hand for the first Z home");

    auto& settings = SystemSettingsManager::instance();
    settings.init_subjects();
    settings.set_language("de");
    CHECK(std::string(lv_subject_get_string(text)) ==
          "Für die erste Z-Referenzfahrt ein Werkzeug von Hand einsetzen");

    settings.set_language("en");
    CHECK(std::string(lv_subject_get_string(text)) == "Seat a tool by hand for the first Z home");
    PrinterStateTestAccess::reset(state);
}

// Precedence across every procedure

TEST_CASE("tool offset calibration: each procedure outranks the ones after it",
          "[tool_offset_cal]") {
    // Every row's signal at once, then each removed in precedence order.
    const std::vector<std::string> u1 = {"gcode_macro _EXTRUDER_OFFSET_ACTION_PRESTART",
                                         "gcode_macro _EXTRUDER_OFFSET_ACTION_EXIT"};
    std::vector<std::string> u1_steps;
    for (int t = 0; t < 4; ++t) {
        for (const char* step :
             {"HEAT", "AUTO_CLEAN", "MANUAL_CLEAN", "WAIT_COOL", "PROBE_CALIBRATE"}) {
            u1_steps.push_back(std::string("gcode_macro _EXTRUDER_OFFSET_ACTION_") + step + "_T" +
                               std::to_string(t));
        }
    }
    const std::vector<std::string> indx = {"indx",
                                           "save_variables",
                                           "gcode_macro TOOL_POSITIONS",
                                           "gcode_macro _TOOLCHANGE_VARS",
                                           "gcode_macro CHANGE_TOOL",
                                           "gcode_macro PARK_TOOL",
                                           "gcode_macro MANUAL_TOOL_SEAT",
                                           "gcode_macro MANUAL_TOOL_REMOVE"};
    const std::vector<std::string> panel = {"toolchanger", "tool T0", "tool T1",
                                            "gcode_macro CALIBRATE_TOOL_OFFSETS"};
    const std::vector<std::string> prompt = {"toolchanger", "gcode_macro CALIBRATE_EXTRUDERS"};

    auto build = [&](bool with_u1, bool with_indx, bool with_panel, bool with_prompt) {
        json objects = json::array({"gcode_move", "toolhead", "extruder"});
        auto add = [&](const std::vector<std::string>& names) {
            for (const auto& n : names) {
                objects.push_back(n);
            }
        };
        if (with_u1) {
            add(u1);
            add(u1_steps);
        }
        if (with_indx) {
            add(indx);
        }
        if (with_panel) {
            add(panel);
        }
        if (with_prompt) {
            add(prompt);
        }
        PrinterDiscovery hw;
        hw.parse_objects(objects);
        return hw;
    };

#if HELIX_HAS_SNAPMAKER
    const cal::Procedure all = cal::resolve_procedure(build(true, true, true, true));
    CHECK(all.kind == cal::ProcedureKind::GuidedFlow);
    CHECK(all.flow_id == helix::snapmaker::nozzle_offset::kGuidedFlowId);
#endif
    const cal::Procedure no_u1 = cal::resolve_procedure(build(false, true, true, true));
    CHECK(no_u1.kind == cal::ProcedureKind::GuidedFlow);
    CHECK(no_u1.flow_id == "indx_seat_by_hand");

    const cal::Procedure no_flow = cal::resolve_procedure(build(false, false, true, true));
    CHECK(no_flow.kind == cal::ProcedureKind::Panel);
    CHECK(no_flow.gcode == "CALIBRATE_TOOL_OFFSETS");

    const cal::Procedure prompt_only = cal::resolve_procedure(build(false, false, false, true));
    CHECK(prompt_only.kind == cal::ProcedureKind::PrinterPrompt);
    CHECK(prompt_only.gcode == "CALIBRATE_EXTRUDERS");
    CHECK(prompt_only.flow_id.empty());

    const cal::Procedure none = cal::resolve_procedure(build(false, false, false, false));
    CHECK(none.kind == cal::ProcedureKind::None);
    CHECK(none.gcode.empty());
    CHECK(none.flow_id.empty());
    CHECK_FALSE(cal::supported(build(false, false, false, false)));
}
