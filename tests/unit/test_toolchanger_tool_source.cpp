// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolchanger_tool_source.cpp
 * @brief Dock sensors, not toolchanger.tool_number, say what is on the head.
 *
 * Irbis3D/MedusaHC ships Macros/toolchanger.cfg with `verify_tool_pickup: False`
 * and `require_tool_present: False`, so klipper-toolchanger never checks what it
 * picked up: `toolchanger.tool_number` is only ever "what SELECT_TOOL last set".
 * The physical answer comes off dock sensors, via pin_watch.py, and the official
 * controller treats it as authoritative (`_current_tool()` returns
 * `pin_watch.current_tool`, and `sensor_error` is `current_tool == -2`).
 *
 * The controller's [medusahc] status carries operation / last_error /
 * sensor_error / sensors.
 */

#include "printer_discovery.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <json.hpp>
#include <string>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

PrinterDiscovery medusahc_hw(bool official_macros = false) {
    PrinterDiscovery hw;
    auto objects = json::array(
        {"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3", "pin_watch io", "extruder"});
    if (official_macros) {
        objects.push_back("gcode_macro MHC_OPEN");
        objects.push_back("gcode_macro MHC_CLOSE");
    }
    hw.parse_objects(objects);
    return hw;
}

} // namespace

// Which objects get subscribed

TEST_CASE("A MedusaHC subscribes both its sensor objects", "[toolchanger][toolsource]") {
    auto objects = toolchanger_addon::required_status_objects(medusahc_hw());
    REQUIRE(objects.size() == 2);
    CHECK(objects[0] == "medusahc");
    // The real section name, not a guess: [pin_watch io] is what upstream ships,
    // but the name is configurable, so it has to come from discovery.
    CHECK(objects[1] == "pin_watch io");
}

// Feeder macros

TEST_CASE("The feeder's OPEN and CLOSE commands follow the macro settings",
          "[toolchanger][toolsource][feeder][macro]") {
    struct Row {
        const char* name;
        bool official_macros;
        const char* open_setting;
        const char* close_setting;
        const char* open_gcode;
        const char* close_gcode;
        const char* open_choice;
    };
    // The controller's OPEN/CLOSE forward to its MHC_* commands and work on a
    // parked tool, and the stock config has only the plain names. A never-set
    // setting can read back empty.
    const Row rows[] = {
        {"stock build", false, "auto", "auto", "OPEN", "CLOSE", "auto"},
        {"official macros", true, "auto", "auto", "OPEN", "CLOSE", "auto"},
        {"never set", true, "", "", "OPEN", "CLOSE", "auto"},
        {"override", true, "CUSTOM_RELEASE", "CUSTOM_GRIP", "CUSTOM_RELEASE", "CUSTOM_GRIP",
         "CUSTOM_RELEASE"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto f = toolchanger_addon::resolve_feeder(medusahc_hw(row.official_macros),
                                                   row.open_setting, row.close_setting);
        REQUIRE(f.present);
        CHECK(f.open_gcode == row.open_gcode);
        CHECK(f.close_gcode == row.close_gcode);
        CHECK(f.open_choice == row.open_choice);
        // The detected default is kept so picking "auto" again restores it.
        CHECK(f.detected_open == "OPEN");
        CHECK(f.detected_close == "CLOSE");
        // The stock build has no macro worth offering, so it has no picker.
        if (row.official_macros) {
            REQUIRE_FALSE(f.macro_options.empty());
            CHECK(f.macro_options[0] == std::string(toolchanger_addon::kAutoMacro));
        }
    }
}

TEST_CASE("The macro picker offers only plausible macros", "[toolchanger][feeder][macro]") {
    PrinterDiscovery hw;
    hw.parse_objects(
        json::array({"toolchanger", "tool T0", "pin_watch io", "extruder", "gcode_macro MHC_OPEN",
                     "gcode_macro MHC_CLOSE", "gcode_macro OPEN", "gcode_macro CLOSE",
                     // Noise: a printer has hundreds of these.
                     "gcode_macro PRINT_START", "gcode_macro BED_MESH_CALIBRATE", "gcode_macro G32",
                     "gcode_macro LOAD_FILAMENT"}));

    auto candidates = toolchanger_addon::feeder_macro_candidates(hw);
    CHECK(std::find(candidates.begin(), candidates.end(), "MHC_OPEN") != candidates.end());
    CHECK(std::find(candidates.begin(), candidates.end(), "CLOSE") != candidates.end());
    CHECK(std::find(candidates.begin(), candidates.end(), "PRINT_START") == candidates.end());
    CHECK(std::find(candidates.begin(), candidates.end(), "G32") == candidates.end());

    // A changer with no feeder add-on offers no picker at all.
    PrinterDiscovery plain;
    plain.parse_objects(json::array({"toolchanger", "tool T0", "gcode_macro OPEN"}));
    CHECK(toolchanger_addon::feeder_macro_candidates(plain).empty());
    CHECK(toolchanger_addon::resolve_feeder(plain).macro_options.empty());
}
