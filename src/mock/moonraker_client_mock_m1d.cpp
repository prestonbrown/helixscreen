// SPDX-License-Identifier: GPL-3.0-or-later

// Sovol M1D mock hardware (HELIX_MOCK_PRINTER=m1d / m1d_advanced): a fixed head
// (T0, [extruder]) and six docked nozzles (T1-T6) that the second carriage picks
// up, driven by one [flexible_extruder], each with its own [heater_generic
// Nozzle_<n>]. Object names, limits, status fields and homing behavior follow the
// stock firmware. The Advanced adds [heater_generic chamber_temp]; its board is
// optional, so the Essential has neither the heater nor M141/M191.
//
// ASSUMED: the feeder rests with channel n on nozzle n and channel 5 empty.

#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr int kNozzles = 6;
constexpr int kSwapMs = 1500;

std::string nozzle_name(int number) {
    return "Nozzle_" + std::to_string(number); // i18n: do not translate (Klipper object name)
}

/// toolchanger.tool: the selected tool's whole section name, null with none.
json m1d_tool_object(int tool) {
    return tool >= 0 ? json("tool T" + std::to_string(tool)) // DISPLAY_NUMBERING_OK: wire value
                     : json(nullptr);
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
    for (const char* name : {"toolchanger",
                             "nozzle_changer",
                             "auxiliary_feed",
                             "flexible_extruder",
                             "dual_carriage",
                             "toolhead",
                             "configfile",
                             "quad_gantry_level",
                             "filament_switch_sensor nozzle_filament_0",
                             "filament_switch_sensor nozzle_filament_1",
                             "gcode_macro _T_INNER",
                             "gcode_macro _INPUT_SHAPER",
                             "gcode_macro INPUT_SHAPER",
                             "gcode_macro START_PRINT",
                             "gcode_macro END_PRINT",
                             "gcode_macro _TOOL_LOCATE",
                             "gcode_macro PRIMARY_PRINT",
                             "gcode_macro COPY_PRINT",
                             "gcode_macro MIRROR_PRINT",
                             "gcode_macro M104",
                             "gcode_macro M109",
                             "gcode_macro M106",
                             "gcode_macro M107"}) {
        objects.push_back(name);
    }
    if (printer_type_ == PrinterType::SOVOL_M1D_ADVANCED) {
        objects.push_back("gcode_macro M141");
        objects.push_back("gcode_macro M191");
    }
    for (int n = 1; n <= kNozzles; ++n) {
        objects.push_back("filament_switch_sensor fil_t" + std::to_string(n));
        objects.push_back("filament_motion_sensor fil_motion_t" + std::to_string(n));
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
    const json limits = {{"min_temp", 0.0}, {"max_temp", 315.0}};
    // The stock config allows extrusion at any temperature on both extruders.
    sections["extruder"] = {{"min_temp", 0.0},
                            {"max_temp", 315.0},
                            {"min_extrude_temp", 0.0},
                            {"nozzle_diameter", 0.4}};
    sections["flexible_extruder"] = {{"min_extrude_temp", 0.0}, {"nozzle_diameter", 0.4}};
    for (int n = 1; n <= kNozzles; ++n) {
        // Klipper lowercases section names in configfile.settings only.
        const std::string name = "heater_generic " + nozzle_name(n);
        sections[as_settings ? helix::text_io::to_lower(name) : name] = limits;
    }
    sections["heater_bed"] = {{"min_temp", 0.0}, {"max_temp", 110.0}};
    if (printer_type_ == PrinterType::SOVOL_M1D_ADVANCED) {
        sections["heater_generic chamber_temp"] = {{"min_temp", 0.0}, {"max_temp", 65.0}};
        sections[as_settings ? "gcode_macro m141" : "gcode_macro M141"] = {
            {"gcode", "SET_HEATER_TEMPERATURE HEATER=chamber_temp TARGET={params.S}"}};
    }
    sections["toolchanger"] = {{"initialize_on", "manual"}};
    sections["dual_carriage"] = {{"axis", "x"}, {"position_min", 0.0}, {"position_max", 373.0}};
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
        changer["tool"] = m1d_tool_object(tool);
    }
    for (int t = 0; t <= kNozzles; ++t) {
        const std::string name = "tool T" + std::to_string(t);
        if (objects.contains(name)) {
            status[name]["extruder"] = t == 0 ? "extruder" : "flexible_extruder";
            status[name]["heater"] = t == 0 ? "extruder" : "flexible_extruder";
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
        feed["current_channel"] = 1;
        feed["selector_homed"] = true;
        feed["sync_mode"] = true;
        feed["loading"] = false;
        feed["unloading"] = false;
        feed["prefeeding"] = false;
    }
    if (objects.contains("nozzle_changer")) {
        status["nozzle_changer"] = m1d_nozzle_changer_status();
    }
    if (objects.contains("filament_switch_sensor fil_t5")) {
        status["filament_switch_sensor fil_t5"]["filament_detected"] = false;
    }
    for (const char* fan :
         {"fan_generic fan0", "fan_generic fan1", "fan_generic fan2", "fan_generic fan3"}) {
        if (objects.contains(fan)) {
            status[fan] = {{"speed", 0.0}};
        }
    }
}

json MoonrakerClientMock::Impl::m1d_nozzle_changer_status() const {
    const int mounted = m1d_bound_.load();
    json changer = {{"has_nozzle_attached", mounted > 0},
                    {"current_nozzle_id", mounted > 0 ? mounted : -1},
                    {"system_state", "IDLE"},
                    {"lock_status", mounted > 0 ? "LOCKED" : "OPEN"}};
    for (int n = 1; n <= kNozzles; ++n) {
        // 1 while the nozzle sits in its dock.
        changer["nozzle_" + std::to_string(n) + "_state"] = n == mounted ? 0 : 1;
    }
    return changer;
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_m1d(const std::string& gcode) {
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t\n"));
    const std::string params = gcode.substr(cmd.size());
    // Makes the changer ready with `tool` selected, or leaves the selection as it is.
    const auto initialize = [this](std::optional<int> tool) {
        if (tool) {
            toolchanger_tool_ = *tool;
            m1d_on_right_ = *tool > 0;
        } else if (!m1d_initialized_.load()) {
            toolchanger_tool_ = -1;
        }
        m1d_initialized_ = true;
        const int selected = toolchanger_tool_.load();
        dispatch_status_update({{"toolchanger",
                                 {{"status", "ready"},
                                  {"tool_number", selected},
                                  {"tool", m1d_tool_object(selected)}}},
                                {"toolhead", {{"extruder", toolhead_extruder()}}}});
    };
    // Sovol's [homing_override] ends by selecting T0, except when it homes Y alone.
    // G28 goes on to the homing handler.
    if (cmd == "G28") {
        const bool y_only = params.find('Y') != std::string::npos &&
                            params.find('X') == std::string::npos &&
                            params.find('Z') == std::string::npos;
        initialize(y_only ? std::nullopt : std::optional<int>(0));
        return std::nullopt;
    }
    if (cmd == "INITIALIZE_TOOLCHANGER") {
        const size_t at = params.find("T=");
        initialize(at == std::string::npos
                       ? std::nullopt
                       : helix::text_io::parse_leading<int>(params.substr(at + 2)));
        return 0;
    }
    std::optional<int> requested;
    if (cmd == "_T_INNER") {
        const size_t at = params.find(" T=");
        requested = at == std::string::npos
                        ? std::nullopt
                        : helix::text_io::parse_leading<int>(params.substr(at + 3));
    } else if (cmd.size() == 2 && cmd[0] == 'T' &&
               std::isdigit(static_cast<unsigned char>(cmd[1]))) {
        requested = cmd[1] - '0';
    }
    if (!requested) {
        return std::nullopt;
    }
    const int tool = *requested;
    if (tool > kNozzles) {
        dispatch_gcode_response("!! Unknown command:\"" + cmd + "\"");
        return 1;
    }
    if (get_homed_axes().find("xyz") == std::string::npos) {
        gcode_home("G28");
        initialize(0);
    }

    // The changer's status never reads "changing": the macro moves the nozzles itself
    // and ends with SELECT_TOOL.
    const auto finish = [this, tool] {
        toolchanger_tool_ = tool;
        m1d_on_right_ = tool > 0;
        if (tool > 0) {
            m1d_bound_ = tool;
        }
        json update = {
            {"toolchanger",
             {{"status", "ready"}, {"tool_number", tool}, {"tool", m1d_tool_object(tool)}}},
            {"toolhead", {{"extruder", toolhead_extruder()}}},
            {"nozzle_changer", m1d_nozzle_changer_status()}};
        if (tool > 0) {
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
    m1d_on_right_ = true;
    dispatch_status_update({{"toolhead", {{"extruder", toolhead_extruder()}}}});
    play_console_steps({}, scaled_interval_ms(kSwapMs), finish);
    return 0;
}
