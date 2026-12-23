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
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::toolchanger_addon::read_tool;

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

// Reading a status frame

TEST_CASE("A status frame reads as the mounted tool and the dock state",
          "[toolchanger][toolsource][docks][last_error]") {
    using Docks = std::vector<std::optional<bool>>;
    struct Row {
        const char* name;
        json frame;
        std::optional<int> current_tool;
        std::optional<bool> sensor_error = std::nullopt;
        std::optional<std::string> operation = std::nullopt;
        std::optional<int> target_tool = std::nullopt;
        Docks docks = {};
        std::optional<bool> head_loaded = std::nullopt;
    };
    const Row rows[] = {
        {"the official medusahc schema",
         {{"medusahc",
           {{"operation", "picking"},
            {"current_tool", 2},
            {"target_tool", 2},
            {"last_error", ""},
            {"feeder_open", false},
            {"sensor_error", false},
            {"tool_count", 4}}}},
         2,
         false,
         "picking",
         2},
        // klipper-toolchanger collapses both directions into "changing".
        {"dropping",
         {{"medusahc", {{"operation", "dropping"}, {"current_tool", -1}}}},
         -1,
         false,
         "dropping"},
        // -2 means the sensors disagree, which is not the same as no tool.
        {"-2 is a sensor error", {{"medusahc", {{"current_tool", -2}}}}, -2, true},
        {"an explicit flag",
         {{"medusahc", {{"sensor_error", true}, {"current_tool", 1}}}},
         1,
         true},
        // pin_watch.py's whole get_status() is {"current_tool": int}.
        {"pin_watch alone", {{"pin_watch io", {{"current_tool", 3}}}}, 3, false},
        {"medusahc wins over pin_watch",
         {{"medusahc", {{"operation", "idle"}, {"current_tool", 2}}},
          {"pin_watch io", {{"current_tool", 3}}}},
         2},
        // sensors.e is the toolhead sensor, sensors.tN is dock N (1 = seated).
        {"every dock, T3 on the head",
         {{"medusahc",
           {{"current_tool", 3},
            {"sensors",
             {{"e", 1}, {"t5", 1}, {"t4", 1}, {"t3", 0}, {"t2", 1}, {"t1", 1}, {"t0", 1}}}}}},
         3,
         std::nullopt,
         std::nullopt,
         std::nullopt,
         Docks{true, true, true, false, true, true},
         true},
        {"an empty toolhead sensor",
         {{"medusahc", {{"current_tool", -1}, {"sensors", {{"e", 0}, {"t0", 1}, {"t1", 1}}}}}},
         -1,
         std::nullopt,
         std::nullopt,
         std::nullopt,
         Docks{true, true},
         false},
        // Moonraker republishes only changed fields: the unmentioned dock is unknown, not empty.
        {"a dock nobody reported",
         {{"medusahc", {{"sensors", {{"t0", 1}, {"t2", 0}}}}}},
         std::nullopt,
         std::nullopt,
         std::nullopt,
         std::nullopt,
         Docks{true, std::nullopt, false}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto r = read_tool(row.frame);
        REQUIRE(r.has_value());
        CHECK(r->current_tool == row.current_tool);
        if (row.sensor_error)
            CHECK(r->sensor_error == *row.sensor_error);
        if (row.operation)
            CHECK(r->operation == *row.operation);
        CHECK(r->target_tool == row.target_tool);
        CHECK(r->docks == row.docks);
        CHECK(r->head_loaded == row.head_loaded);
    }

    // No news is not "cleared": none of these may unseat the mounted tool.
    for (const json& silent : {json{{"toolchanger", {{"status", "ready"}}}},
                               json{{"medusahc", json::object()}}, json::array()}) {
        CAPTURE(silent.dump());
        CHECK_FALSE(read_tool(silent).has_value());
    }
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

// Who owns the swap

TEST_CASE("Each changer's swap commands come from the objects it publishes",
          "[toolchanger][toolsource][commands]") {
    struct Row {
        const char* name;
        json objects;
        const char* select_prefix; // empty: the backend keeps SELECT_TOOL/UNSELECT_TOOL
        const char* unselect;
        bool initialize;
    };
    const Row rows[] = {
        // klipper-toolchanger only mirrors the detected tool: the machine keeps its own T<n>
        // macros, and UNSELECT_TOOL there runs an empty dropoff_gcode.
        {"MedusaHC beside klipper-toolchanger",
         {"toolchanger", "tool T0", "tool T1", "pin_watch io", "extruder"},
         "T",
         "DROP_TOOL",
         true},
        {"plain klipper-toolchanger",
         {"toolchanger", "tool T0", "tool T1", "extruder"},
         "",
         "",
         false},
        // [ff_toolchange] publishes read-only toolchanger views; its SELECT_TOOL parses a tool
        // number and it has no INITIALIZE_TOOLCHANGER.
        {"SELECT_TOOL by tool number",
         {"toolchanger", "tool T0", "tool T1", "ff_tool 0", "ff_tool 1", "ff_toolchange",
          "ff_tool_offset", "extruder", "extruder1"},
         "SELECT_TOOL T=",
         "UNSELECT_TOOL",
         false},
        {"no klipper-toolchanger",
         {"pin_watch io", "medusahc", "gcode_macro T0", "gcode_macro T1", "gcode_macro DROP_TOOL",
          "extruder", "extruder1", "toolhead"},
         "T",
         "DROP_TOOL",
         false},
        {"MedusaHC with no DROP_TOOL macro",
         {"pin_watch io", "medusahc", "gcode_macro T0", "gcode_macro T1", "extruder", "extruder1",
          "toolhead"},
         "T",
         "MHC_DROP\nMHC_CLOSE",
         false},
        // Two hot ends and no changer module: only T<n> exists, and nothing names an unmount.
        {"no changer module", {"extruder", "extruder1", "toolhead"}, "T", "", false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrinterDiscovery hw;
        hw.parse_objects(row.objects);
        auto cmds = toolchanger_addon::resolve_tool_commands(hw);
        CHECK(cmds.present == (*row.select_prefix != '\0'));
        CHECK(cmds.select_prefix == row.select_prefix);
        CHECK(cmds.unselect == row.unselect);
        CHECK(cmds.initialize_available == row.initialize);
        // Every row but the last has a changer, whose own report names the tool.
        CHECK(toolchanger_addon::fixed_head_extruders(hw).empty() == (&row != std::end(rows) - 1));
    }

    // The read-only views already read toolchanger.tool_number off the dock
    // sensors, so there is no add-on sensor object to subscribe.
    PrinterDiscovery views;
    views.parse_objects(rows[2].objects);
    CHECK_FALSE(toolchanger_addon::resolve_tool_sensor(views).present);
    CHECK(toolchanger_addon::required_status_objects(views).empty());
}

// Which -2 readings are faults

TEST_CASE("Only a -2 nothing explains is a sensor fault", "[toolchanger][toolsource]") {
    struct Row {
        const char* name;
        json reading;
        bool published; // the controller's own flag, not one derived from -2
        bool in_flight;
        bool fault;
    };
    const Row rows[] = {
        {"derived, mid-swap is transitional",
         {{"operation", "changing"}, {"current_tool", -2}},
         false,
         true,
         false},
        {"derived, at rest", {{"operation", "changing"}, {"current_tool", -2}}, false, false, true},
        {"published, mid-swap", {{"sensor_error", true}, {"current_tool", 1}}, true, true, true},
        {"published, no carriage reading", {{"sensor_error", true}}, true, false, true},
        {"published, carriage -2",
         {{"sensor_error", true}, {"current_tool", -2}},
         true,
         false,
         true},
        // At rest beside a definite carriage the flag is a past failure.
        {"published, at rest, empty",
         {{"sensor_error", true}, {"current_tool", -1}},
         true,
         false,
         false},
        {"published, at rest, a tool",
         {{"sensor_error", true}, {"current_tool", 2}},
         true,
         false,
         false},
        {"clean, mid-swap", {{"operation", "idle"}, {"current_tool", 1}}, false, true, false},
        {"clean, at rest", {{"operation", "idle"}, {"current_tool", 1}}, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto r = read_tool(json{{"medusahc", row.reading}});
        REQUIRE(r.has_value());
        CHECK(r->sensor_error_reported == row.published);
        CHECK(toolchanger_addon::sensor_error_is_fault(*r, row.in_flight) == row.fault);
    }
}
