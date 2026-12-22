// SPDX-License-Identifier: GPL-3.0-or-later

// MedusaHC is a capability on top of a tool changer, never its own AMS: [pin_watch io] is the
// object no stock Klipper module has, and it must never pick the AMS backend. A printer with more
// than one hot end and no filament system gets the tool changer backend, one slot per tool (#1350).

#include "printer_discovery.h"
#include "toolchanger_addon.h"

#include <json.hpp> // nlohmann/json from libhv
#include <string>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

/// Object list a stock upstream MedusaHC reports. Sources, all on
/// Irbis3D/MedusaHC@main: Macros/toolchanger.cfg ([toolchanger] + [tool T0..T3]),
/// Macros/MHC_config.cfg ([pin_watch io], [gcode_macro T0..T3], [servo my_servo],
/// [extruder]..[extruder3]). printer.cfg:20 includes toolchanger.cfg uncommented,
/// so these objects are live on a default install.
json upstream_medusahc_objects() {
    return json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3", "pin_watch io",
                        "servo my_servo", "gcode_macro T0", "gcode_macro T1", "gcode_macro T2",
                        "gcode_macro T3", "extruder", "extruder1", "extruder2", "extruder3",
                        "toolhead", "gcode_move", "configfile"});
}

/// Object list of Irbis3D's Python controller running without
/// klipper-toolchanger: [pin_watch io] reads the docks, [medusahc] owns the
/// swap, and the machine's own T<n> macros drive it. Trimmed to what detection
/// reads.
json controller_tn_objects() {
    return json::array({"pin_watch io",     "medusahc",          "medusahc_calibrate",
                        "gcode_macro T0",   "gcode_macro T1",    "gcode_macro T2",
                        "gcode_macro T3",   "gcode_macro T4",    "gcode_macro T5",
                        "gcode_macro OPEN", "gcode_macro CLOSE", "servo my_servo",
                        "extruder",         "extruder1",         "extruder2",
                        "extruder3",        "extruder4",         "extruder5",
                        "toolhead",         "gcode_move",        "configfile"});
}

} // namespace

TEST_CASE("MedusaHC and multi-tool detection from the object list",
          "[printer_discovery][medusahc][multitool][regression]") {
    struct Row {
        const char* name;
        json objects;
        bool addon;    // toolchanger_addon::present()
        bool medusahc; // a [medusahc] section
        AmsType system;
        size_t tools; // named T0, T1, ...
    };
    const Row rows[] = {
        {"upstream MedusaHC: tool objects win over four extruders", upstream_medusahc_objects(),
         true, false, AmsType::TOOL_CHANGER, 4},
        {"controller without klipper-toolchanger: a tool per extruder", controller_tn_objects(),
         true, true, AmsType::TOOL_CHANGER, 6},
        {"pin_watch without a changer",
         {"pin_watch io", "extruder", "toolhead"},
         false,
         false,
         AmsType::NONE,
         0},
        {"plain klipper-toolchanger",
         {"toolchanger", "tool T0", "tool T1", "extruder"},
         false,
         false,
         AmsType::TOOL_CHANGER,
         2},
        {"pin_watch is matched exactly",
         {"toolchanger", "tool T0", "pin_watchdog", "extruder"},
         false,
         false,
         AmsType::TOOL_CHANGER,
         1},
        {"[medusahc] without pin_watch",
         {"medusahc", "gcode_macro T0", "gcode_macro T1", "extruder", "extruder1", "toolhead"},
         false,
         true,
         AmsType::TOOL_CHANGER,
         2},
        {"medusahc_calibrate alone",
         {"medusahc_calibrate", "extruder", "toolhead"},
         false,
         false,
         AmsType::NONE,
         0},
        // Shipping families a MedusaHC signal must not re-type.
        {"Snapmaker U1 and its T<n> macros",
         {"filament_detect", "gcode_macro T4", "gcode_macro T5", "gcode_macro T6",
          "gcode_macro T31", "extruder", "toolhead"},
         false,
         false,
         AmsType::SNAPMAKER,
         0},
        {"Happy Hare",
         {"mmu", "gcode_macro T0", "gcode_macro T1", "toolhead"},
         false,
         false,
         AmsType::HAPPY_HARE,
         0},
        {"AD5X IFS",
         {"filament_motion_sensor ifs_motion_sensor", "gcode_macro T0", "extruder"},
         false,
         false,
         AmsType::AD5X_IFS,
         0},
        {"QIDI Box",
         {"box_stepper slot0", "box_stepper slot1", "gcode_macro T0", "extruder"},
         false,
         false,
         AmsType::QIDI_BOX,
         0},
        {"an MMU beside pin_watch and a changer",
         {"mmu", "pin_watch io", "toolchanger", "tool T0", "tool T1"},
         true,
         false,
         AmsType::HAPPY_HARE,
         2},
        // More than one hot end, whoever built it.
        {"IDEX with T<n> macros",
         {"extruder", "extruder1", "gcode_macro T0", "gcode_macro T1", "heater_bed", "toolhead"},
         false,
         false,
         AmsType::TOOL_CHANGER,
         2},
        {"a single hot end",
         {"extruder", "heater_bed", "gcode_macro T0", "toolhead"},
         false,
         false,
         AmsType::NONE,
         0},
        {"a mixing hotend's extruder_stepper",
         {"extruder", "extruder_stepper e1", "extruder_stepper e2", "heater_bed", "toolhead"},
         false,
         false,
         AmsType::NONE,
         0},
        {"an MMU on two extruders",
         {"mmu", "extruder", "extruder1", "heater_bed", "toolhead"},
         false,
         false,
         AmsType::HAPPY_HARE,
         2},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterDiscovery hw;
        hw.parse_objects(row.objects);

        CHECK(helix::toolchanger_addon::present(hw) == row.addon);
        CHECK(hw.has_medusahc() == row.medusahc);
        CHECK(hw.mmu_type() == row.system);
        const auto& systems = hw.detected_ams_systems();
        REQUIRE(systems.size() == (row.system == AmsType::NONE ? 0u : 1u));
        if (!systems.empty()) {
            CHECK(systems[0].type == row.system);
        }
        if (row.system == AmsType::TOOL_CHANGER) {
            CHECK_FALSE(hw.has_mmu());
        }
        REQUIRE(hw.tool_names().size() == row.tools);
        for (size_t i = 0; i < row.tools; ++i) {
            CHECK(hw.tool_names()[i] == "T" + std::to_string(i));
        }
    }

    PrinterDiscovery hw;
    hw.parse_objects(controller_tn_objects());
    CHECK(hw.has_pin_watch());
    // The flag says what the object list said: there is no [toolchanger].
    CHECK_FALSE(hw.has_tool_changer());
    // The next parse starts over.
    hw.parse_objects(json::array({"extruder", "toolhead"}));
    CHECK_FALSE(helix::toolchanger_addon::present(hw));
}
