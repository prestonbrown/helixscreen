// SPDX-License-Identifier: GPL-3.0-or-later

// Sovol M1D mock hardware (HELIX_MOCK_PRINTER=m1d / m1d_advanced): a fixed head
// (T0, [extruder]) and six docked nozzles (T1-T6) that the second carriage picks
// up, driven by one [flexible_extruder], each with its own [heater_generic
// Nozzle_<n>].
//
// Read from a source: the object names, T0-T6, initialize_on: manual with homing
// initializing the changer, flexible_extruder.bound_heater, fan0 (T0) and fan1
// (right head), 300 C nozzles, 100 C bed, 60 C chamber, 300x300x350 with one
// head, 0.4 mm nozzles, the tool offsets (a real M1D's, out of an emulator).
//
// ASSUMED, to be corrected against a real printer:
//   - bound_heater reads as the short name ("Nozzle_3"), "" with nothing bound
//   - a swap leaves the old nozzle before the new one is bound, with no other frame
//   - T0 leaves the right head's nozzle bound where it is
//   - nothing is bound at boot, and homing then mounts T0
//   - the chamber heater is [heater_generic chamber]
//   - min_extrude_temp 170 and min_temp 0 on every nozzle
//   - [dual_carriage] travel X 60..360, and the offsets' sign
//   - each [tool] reports fan: null
//   - no probe, filament sensor or status fields for [nozzle_changer]: the printer
//     has an eddy probe whose Klipper name no source gives
//   - the feeder ([auxiliary_feed], fields from Sovol's Klipper) rests, with
//     channel n on nozzle n and channel 5 empty

#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <array>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr int kNozzles = 6;
constexpr int kSwapMs = 1500;

std::string nozzle_name(int number) {
    return "Nozzle_" + std::to_string(number); // i18n: do not translate (Klipper object name)
}
} // namespace

bool MoonrakerClientMock::Impl::is_mock_m1d() const {
    return printer_type_ == PrinterType::SOVOL_M1D ||
           printer_type_ == PrinterType::SOVOL_M1D_ADVANCED;
}

void MoonrakerClientMock::Impl::append_m1d_objects(json& objects) const {
    if (!is_mock_m1d()) {
        return;
    }
    for (const char* name :
         {"toolchanger", "nozzle_changer", "auxiliary_feed", "flexible_extruder", "dual_carriage",
          "toolhead", "configfile", "quad_gantry_level", "gcode_macro _T_INNER",
          "gcode_macro START_PRINT", "gcode_macro END_PRINT", "gcode_macro _TOOL_LOCATE"}) {
        objects.push_back(name);
    }
    for (int t = 0; t <= kNozzles; ++t) {
        objects.push_back("tool T" + std::to_string(t));
        objects.push_back("gcode_macro T" + std::to_string(t));
    }
}

void MoonrakerClientMock::Impl::append_m1d_heaters(std::vector<std::string>& heaters,
                                                   std::vector<std::string>& sensors) const {
    if (!is_mock_m1d()) {
        return;
    }
    for (int n = 1; n <= kNozzles; ++n) {
        heaters.push_back("heater_generic " + nozzle_name(n));
        sensors.push_back("heater_generic " + nozzle_name(n));
    }
}

json MoonrakerClientMock::Impl::m1d_config_sections(bool as_settings) const {
    json sections = json::object();
    if (!is_mock_m1d()) {
        return sections;
    }
    const json limits = {{"min_temp", 0.0},
                         {"max_temp", 300.0},
                         {"min_extrude_temp", 170.0},
                         {"nozzle_diameter", 0.4}};
    sections["extruder"] = {{"nozzle_diameter", 0.4}};
    sections["flexible_extruder"] = {{"min_extrude_temp", 170.0}, {"nozzle_diameter", 0.4}};
    for (int n = 1; n <= kNozzles; ++n) {
        // Klipper lowercases section names in configfile.settings only.
        const std::string name = "heater_generic " + nozzle_name(n);
        sections[as_settings ? helix::text_io::to_lower(name) : name] = limits;
    }
    sections["heater_bed"] = {{"min_temp", 0.0}, {"max_temp", 100.0}};
    if (printer_type_ == PrinterType::SOVOL_M1D_ADVANCED) {
        sections["heater_generic chamber"] = {{"min_temp", 0.0}, {"max_temp", 60.0}};
    }
    sections["toolchanger"] = {{"initialize_on", "manual"}};
    sections["dual_carriage"] = {{"axis", "x"}, {"position_min", 60.0}, {"position_max", 360.0}};
    for (const char* stepper : {"stepper_y1", "stepper_z1", "stepper_z2", "stepper_z3"}) {
        sections[stepper] = json::object();
    }
    return sections;
}

double MoonrakerClientMock::Impl::m1d_tool_offset(int tool, helix::Axis axis) {
    static constexpr std::array<std::array<double, 3>, kNozzles + 1> kOffsets = {
        {{0.0, 0.0, 0.0},
         {-0.891, 0.224, -0.064},
         {-0.840, 0.448, -0.124},
         {-0.827, 0.240, -0.085},
         {-0.815, 0.360, -0.058},
         {-0.845, 0.258, -0.042},
         {-0.778, 0.130, -0.096}}};
    if (tool < 0 || tool > kNozzles) {
        return 0.0;
    }
    return kOffsets[static_cast<size_t>(tool)][helix::axis_index(axis)];
}

void MoonrakerClientMock::Impl::append_m1d_status(json& status, const json& objects) const {
    if (!is_mock_m1d()) {
        return;
    }
    const int tool = m1d_initialized_.load() ? toolchanger_tool_.load() : -1;
    if (objects.contains("toolchanger")) {
        json& changer = status["toolchanger"];
        changer["status"] = m1d_initialized_.load() ? "ready" : "uninitialized";
        changer["tool_number"] = tool;
        changer["tool"] = tool >= 0 ? json("T" + std::to_string(tool)) // DISPLAY_NUMBERING_OK: wire
                                    : json(nullptr);
    }
    for (int t = 0; t <= kNozzles; ++t) {
        const std::string name = "tool T" + std::to_string(t);
        if (objects.contains(name)) {
            status[name]["extruder"] = t == 0 ? "extruder" : "flexible_extruder";
            status[name]["fan"] = nullptr;
            status[name]["active"] = t == tool;
        }
    }
    if (objects.contains("flexible_extruder")) {
        const int bound = m1d_bound_.load();
        status["flexible_extruder"] = {{"bound_heater", bound > 0 ? nozzle_name(bound) : ""}};
    }
    if (objects.contains("auxiliary_feed")) {
        json& feed = status["auxiliary_feed"];
        for (int n = 1; n <= kNozzles; ++n) {
            feed["nozzle_to_channel"][std::to_string(n)] = n;
            feed["switch_states"].push_back(n != 5);
        }
        feed["current_channel"] = 0;
        feed["loading"] = false;
        feed["unloading"] = false;
    }
    for (const char* fan : {"fan_generic fan0", "fan_generic fan1"}) {
        if (objects.contains(fan)) {
            status[fan] = {{"speed", 0.0}};
        }
    }
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_m1d(const std::string& gcode) {
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t\n"));
    const auto initialize = [this] {
        m1d_initialized_ = true;
        const int tool = toolchanger_tool_.load();
        dispatch_status_update({{"toolchanger",
                                 {{"status", "ready"},
                                  {"tool_number", tool},
                                  {"tool", "T" + std::to_string(tool)}}}}); // DISPLAY_NUMBERING_OK:
                                                                            // wire value
    };
    // Sovol's [homing_override] ends in INITIALIZE_TOOLCHANGER. G28 goes on to the
    // homing handler.
    if (cmd == "G28") {
        initialize();
        return std::nullopt;
    }
    if (cmd == "INITIALIZE_TOOLCHANGER") {
        initialize();
        return 0;
    }
    if (cmd.size() != 2 || cmd[0] != 'T' || !std::isdigit(static_cast<unsigned char>(cmd[1]))) {
        return std::nullopt;
    }
    const int tool = cmd[1] - '0';
    if (tool > kNozzles) {
        dispatch_gcode_response("!! Unknown command:\"" + cmd + "\"");
        return 1;
    }
    if (get_homed_axes().find("xyz") == std::string::npos) {
        gcode_home("G28");
        initialize();
    }

    const auto finish = [this, tool] {
        toolchanger_tool_ = tool;
        m1d_on_right_ = tool > 0;
        json update = {{"toolchanger",
                        {{"status", "ready"},
                         {"tool_number", tool},
                         {"tool", "T" + std::to_string(tool)}}}, // DISPLAY_NUMBERING_OK: wire value
                       {"toolhead", {{"extruder", toolhead_extruder()}}}};
        if (tool > 0) {
            m1d_bound_ = tool;
            update["flexible_extruder"] = {{"bound_heater", nozzle_name(tool)}};
        }
        dispatch_status_update(update);
        spdlog::info("[MoonrakerClientMock] M1D: T{} mounted", tool);
    };

    // The right head already holds it, or T0, which needs no nozzle.
    if (tool == 0 || tool == m1d_bound_.load()) {
        finish();
        return 0;
    }
    m1d_bound_ = 0;
    m1d_on_right_ = true;
    dispatch_status_update({{"toolchanger", {{"status", "changing"}}},
                            {"toolhead", {{"extruder", toolhead_extruder()}}},
                            {"flexible_extruder", {{"bound_heater", ""}}}});
    play_console_steps({}, scaled_interval_ms(kSwapMs), finish);
    return 0;
}
