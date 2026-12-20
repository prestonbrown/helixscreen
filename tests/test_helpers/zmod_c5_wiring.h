// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "printer_discovery.h"
#include "test_helpers/toolchanger_test_helper.h"
#include "toolchanger_addon.h"

#include <string>
#include <vector>

#include "hv/json.hpp"

namespace helix::test {

/// Objects a Creator 5 Pro on Z-Mod reports (ghzserg/z_c5pro 1.7: c5pro_generic.cfg,
/// zmod_color.py lookups, stock heaters).
inline PrinterDiscovery zmod_c5_discovery() {
    nlohmann::json objects = nlohmann::json::array(
        {"zmod", "zmod_color", "save_variables", "extruder", "extruder1", "extruder2", "extruder3",
         "heater_bed", "toolhead", "gcode_move", "configfile", "gcode_macro OPEN_DOOR"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    for (int i = 0; i < 4; ++i) {
        objects.push_back("filament_switch_sensor fd_ex" + std::to_string(i));
        objects.push_back("filament_motion_sensor fm_ex" + std::to_string(i));
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// The backend holds a mutex, so the helper is built in place and wired here.
inline void wire_zmod(ToolChangerHelper& tc) {
    auto hw = zmod_c5_discovery();
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(hw));
}

/// The C5 with Z-Mod 1.7.4's afclite shim: the AFC objects it registers, with a
/// lane per head. `lanes` names the AFC_lane objects it publishes.
inline PrinterDiscovery zmod_c5_afclite_discovery(const std::vector<std::string>& lanes = {
                                                      "E0", "E1", "E2", "E3"}) {
    nlohmann::json objects =
        nlohmann::json::array({"zmod", "zmod_color", "save_variables", "zmod_afclite", "AFC",
                               "AFC_unit C5", "extruder", "extruder1", "extruder2", "extruder3",
                               "heater_bed", "toolhead", "gcode_move", "configfile"});
    for (const auto& lane : lanes) {
        objects.push_back("AFC_lane " + lane);
    }
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// wire_zmod() plus the feed this discovery offers.
inline void wire_zmod_with(ToolChangerHelper& tc, const PrinterDiscovery& hw) {
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(hw));
    tc.set_tool_feed(toolchanger_addon::resolve_tool_feed(hw));
}

} // namespace helix::test
