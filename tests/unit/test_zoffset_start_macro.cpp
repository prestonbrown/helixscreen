// SPDX-License-Identifier: GPL-3.0-or-later
// start_macro: where the helper call goes in a start macro, and when the config is left alone.
#include "ui_settings_zoffset_start_macro.h"

#include "material_z_offset_start_macro.h"

#include "../catch_amalgamated.hpp"

using namespace helix::material_zoffset::start_macro;
using helix::macro_edit::PrinterConfig;

namespace {

PrinterConfig config(const std::string& printer_cfg, const std::string& macros = {}) {
    PrinterConfig c;
    c.files["printer.cfg"] = printer_cfg + (macros.empty() ? "" : "\n[include macros.cfg]\n");
    if (!macros.empty())
        c.files["macros.cfg"] = macros;
    return c;
}

Plan plan_for(const PrinterConfig& c) {
    return plan(c, "HELIX_MATERIAL_OFFSET", "HELIX_MATERIAL_OFFSET MATERIAL={params.MATERIAL}");
}

const std::string kVoron = "  G28\n  BED_MESH_CLEAR\n  {% if qgl %}\n    QUAD_GANTRY_LEVEL\n"
                           "    G28 Z\n  {% endif %}\n  BED_MESH_CALIBRATE ADAPTIVE=1\n"
                           "  G1 X10 Y10 E5 F600\n";

} // namespace

TEST_CASE("start macro: real start macros get the line in the right spot or are left alone",
          "[zoffset][start_macro]") {
    struct Row {
        const char* name;
        std::string body;
        std::string others; ///< macros the body calls
        Why why;            ///< None: the line is added, between previous and next
        std::string previous{}, next{};
    };
    const std::string kamp =
        "[gcode_macro LINE_PURGE]\ngcode:\n  SAVE_GCODE_STATE NAME=Prepurge\n  G1 X5 Y5 E8\n"
        "  RESTORE_GCODE_STATE NAME=Prepurge\n";
    const std::string tool = "  G28\n  QUAD_GANTRY_LEVEL\n  T{params.TOOL}\n";
    const Why none = Why::None, own = Why::OwnZOffset, unsafe = Why::NoSafePlace;
    const std::vector<Row> rows = {
        {"Voron kit", kVoron, "", none, "{% endif %}", "BED_MESH_CALIBRATE ADAPTIVE=1"},
        {"KAMP pairs after the spot", "  SET_GCODE_OFFSET Z=0\n" + tool + "  LINE_PURGE\n", kamp,
         none, "QUAD_GANTRY_LEVEL", "T{params.TOOL}"},
        {"own offset", "  SET_GCODE_OFFSET Z=0.30\n  G28\n  BED_MESH_PROFILE LOAD=a\n", "", own},
        {"plate adjust", "  SET_GCODE_OFFSET Z_ADJUST=0.05\n  G28\n  QUAD_GANTRY_LEVEL\n", "", own},
        {"offset in a callee", "  _PLATE\n  G28\n  QUAD_GANTRY_LEVEL\n",
         "[gcode_macro _PLATE]\ngcode:\n  SET_GCODE_OFFSET Z={plate}\n", own},
        // A Z calibration, a tap or a touch stores its result as the offset itself.
        {"CALIBRATE_Z", "  G28\n  QUAD_GANTRY_LEVEL\n  CALIBRATE_Z\n  M109 S200\n", "", own},
        {"touch home", "  G28\n  BED_MESH_CALIBRATE\n  CARTOGRAPHER_TOUCH_HOME\n", "", own},
        {"homing after", "  G28\n  QUAD_GANTRY_LEVEL\n  ACCURATE_G28\n", "", unsafe},
        {"KAMP's expression line",
         "  G28\n  QUAD_GANTRY_LEVEL\n  BED_MESH_CALIBRATE\n  (probe_count[0]),\n", "", none,
         "QUAD_GANTRY_LEVEL", "BED_MESH_CALIBRATE"},
        {"unknown macro after", "  G28\n  QUAD_GANTRY_LEVEL\n  VENDOR_PREP\n", "", unsafe},
        {"tool macro sets an offset", tool, "[gcode_macro T1]\ngcode:\n  SET_GCODE_OFFSET Z=0\n",
         unsafe},
        {"state restored after",
         "  SAVE_GCODE_STATE NAME=ps\n  G28\n  QUAD_GANTRY_LEVEL\n  RESTORE_GCODE_STATE NAME=ps\n"
         "  LINE_PURGE\n",
         kamp, unsafe},
        {"no homing", "  M109 S200\n", "", unsafe},
        {"a condition picks the mesh",
         "  G28\n  {% if a %}\n    BED_MESH_CALIBRATE\n  {% else %}\n"
         "    BED_MESH_PROFILE LOAD=a\n  {% endif %}\n",
         "", unsafe},
        {"offset reset after", "  G28\n  SET_GCODE_OFFSET Z=0\n  M109 S200\n", "", unsafe},
        {"leveling after the mesh", "  G28\n  BED_MESH_CALIBRATE\n  QUAD_GANTRY_LEVEL\n", "",
         unsafe},
        {"prints before the spot", "  G1 X1 E5\n  G28\n", "", unsafe},
        {"unbalanced Jinja", "  G28\n  {% if a %}\n  G1 X1\n", "", unsafe},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterConfig c = config("[gcode_macro PRINT_START]\ngcode:\n" + row.body, row.others);
        c.loaded_macros = {"PRINT_START", "VENDOR_PREP", "LINE_PURGE"};
        const Plan p = plan_for(c);
        REQUIRE(p.why == row.why);
        REQUIRE((p.kind == Kind::Add) == (row.why == Why::None));
        if (p.edit) {
            REQUIRE(p.edit->previous == row.previous);
            REQUIRE(p.edit->next == row.next);
        }
    }
}

TEST_CASE("start macro: the line is never added twice", "[zoffset][start_macro]") {
    PrinterConfig c = config("[gcode_macro PRINT_START]\ngcode:\n" + kVoron);
    c.files["printer.cfg"] = plan_for(c).files.at(0).after;
    REQUIRE(plan_for(c).kind == Kind::Calls);
}

TEST_CASE("start macro: a file the firmware keeps is never edited", "[zoffset][start_macro]") {
    const std::string macro = "[gcode_macro PRINT_START]\ngcode:\n  G28\n  QUAD_GANTRY_LEVEL\n";
    PrinterConfig d = config("[include klipper-readonly/shared.cfg]\n");
    d.files["klipper-readonly/shared.cfg"] = macro;
    REQUIRE(plan_for(d).kind == Kind::Managed);
    // A nonzero offset of its own would be replaced by the helper.
    d.files["klipper-readonly/shared.cfg"] = macro + "  SET_GCODE_OFFSET Z=0.2\n";
    REQUIRE(plan_for(d).why == Why::OwnZOffset);
    using helix::macro_edit::managed_by_firmware;
    REQUIRE(managed_by_firmware("fw/x.cfg", "# PLEASE DO NOT EDIT THIS FILE.\n"));
    REQUIRE(managed_by_firmware("mmu/base.cfg", "# THIS FILE IS READ ONLY\n[mmu]\n"));
    REQUIRE(managed_by_firmware("client.cfg", "; This file is read-only.\n"));
    REQUIRE_FALSE(managed_by_firmware("printer.cfg", "# do not edit the pins below\n"));
}

TEST_CASE("start macro: the last definition wins, and no way to write means no edit",
          "[zoffset][start_macro]") {
    const Plan p =
        plan_for(config("[gcode_macro PRINT_START]\ngcode:\n  G28\n",
                        "[gcode_macro PRINT_START]\ngcode:\n  G28\n  QUAD_GANTRY_LEVEL\n"));
    REQUIRE((p.kind == Kind::Add && p.file == "macros.cfg"));
    PrinterConfig c = config("[gcode_macro PRINT_START]\ngcode:\n" + kVoron);
    c.read_only.insert("printer.cfg");
    REQUIRE(plan_for(c).why == Why::ReadOnly);
    c.read_only.clear();
    c.write_refused = true;
    REQUIRE(plan_for(c).why == Why::ReadOnly);
    c.write_refused = false;
    c.save_config_pending = true;
    REQUIRE(plan_for(c).why == Why::StagedValues);
    REQUIRE(plan_for(config("[gcode_macro OTHER]\ngcode:\n  G28\n")).why == Why::NoMacro);
    PrinterConfig outside = config("[printer]\n");
    outside.loaded_macros = {"PRINT_START"};
    REQUIRE(plan_for(outside).why == Why::OutsideConfig);
}

TEST_CASE("start macro panel: what the user is told when the edit ends", "[zoffset][start_macro]") {
    namespace sa = helix::settings_apply;
    const auto ended = [](sa::Outcome o, const char* error = "") {
        return helix::settings::zoffset_start_macro_result({o, sa::Route::Restart, error});
    };
    // Saved and waiting for the restart is a success: "Not added" would have the line added twice.
    REQUIRE(ended(sa::Outcome::SavedForNextRestart).first == "Added");

    // The file moved since the preview: nothing is written.
    PrinterConfig c = config("[gcode_macro PRINT_START]\ngcode:\n" + kVoron);
    const Plan shown = plan_for(c);
    REQUIRE(helix::settings::zoffset_start_macro_same_edit(shown, plan_for(c)));
    c.files["printer.cfg"] += "\n[fan]\npin: PA1\n";
    REQUIRE_FALSE(helix::settings::zoffset_start_macro_same_edit(shown, plan_for(c)));

    // A macro it calls changed: the file is the same, the spot is not.
    const std::string start =
        "[gcode_macro PRINT_START]\ngcode:\n  G28\n  _PREP\n  BED_MESH_CALIBRATE\n";
    PrinterConfig d = config(start, "[gcode_macro _PREP]\ngcode:\n  M109 S200\n");
    const Plan before = plan_for(d);
    d.files["macros.cfg"] = "[gcode_macro _PREP]\ngcode:\n  QUAD_GANTRY_LEVEL\n";
    REQUIRE_FALSE(helix::settings::zoffset_start_macro_same_edit(before, plan_for(d)));
}
