// SPDX-License-Identifier: GPL-3.0-or-later

// Bondtech INDX mock hardware (HELIX_MOCK_AMS=indx): the objects, configfile
// sections and macro state Bondtech's upstream macros publish (BondtechAB/INDX
// macros/*.cfg), so real discovery builds the production AmsBackendIndx under
// --test. A tool change publishes its park and its pickup before the gcode
// acks, as the real macro does, and the heater follows INDX's own
// M104/M109 rule: nothing heats with no tool on the head or a no-hotend tool.

#include "moonraker_client_mock_indx.h"

#include "core/text_io.h"
#include "env_knobs.h"
#include "mock/moonraker_client_mock_impl.h"
#include "mock_persona.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "simulated_clock.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <string>

namespace {

/// The value after "KEY=" on a gcode line, empty when absent.
std::string param(const std::string& gcode, const char* key) {
    const std::string needle = std::string(key) + "=";
    const size_t at = gcode.find(needle);
    if (at == std::string::npos) {
        return {};
    }
    const size_t start = at + needle.size();
    const size_t end = gcode.find_first_of(" \t", start);
    return gcode.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

/// The number after an M-code's letter parameter ("M104 S210" -> "210").
std::string mcode_param(const std::string& gcode, char letter) {
    for (size_t at = gcode.find(' '); at != std::string::npos; at = gcode.find(' ', at + 1)) {
        if (at + 1 < gcode.size() &&
            std::toupper(static_cast<unsigned char>(gcode[at + 1])) == letter) {
            const size_t start = at + 2;
            const size_t end = gcode.find_first_of(" \t", start);
            return gcode.substr(start, end == std::string::npos ? std::string::npos : end - start);
        }
    }
    return {};
}

/// "T<n>" -> n, else -1.
int tool_command(const std::string& cmd) {
    if (cmd.size() < 2 || cmd[0] != 'T' ||
        !std::all_of(cmd.begin() + 1, cmd.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return -1;
    }
    return helix::text_io::parse_leading<int>(cmd.substr(1)).value_or(-1);
}

} // namespace

bool MoonrakerClientMock::Impl::is_mock_indx() const {
    return helix::mock::effective_mock_ams(std::getenv("HELIX_MOCK_AMS"),
                                           std::getenv("HELIX_MOCK_PRINTER")) == "indx";
}

void MoonrakerClientMock::Impl::IndxRig::read_indx_knobs() {
    std::lock_guard<std::mutex> lock(indx_mutex_);
    indx_ = IndxMockState{};
    indx_.tool_count =
        static_cast<int>(helix::env_float("HELIX_MOCK_INDX_TOOLS", 6.0f, 2.0f, 64.0f));
    const char* fault = std::getenv("HELIX_MOCK_INDX_FAULT");
    const std::string f = fault ? fault : "";
    indx_.seat_suspect = f == "seat_suspect" ? 1 : -1;
    indx_.docks_calibrated = f != "docks_uncalibrated";
    indx_.unrecognized = f == "unrecognized";
    indx_.refuse_unhomed = f == "refuse_unhomed";
    indx_.kalico = f == "kalico";
    indx_.spool_macros = helix::env_flag("HELIX_MOCK_INDX_SPOOL_MACROS");
    indx_.screen_api = helix::env_flag("HELIX_MOCK_INDX_API");
    indx_.change_cut = f == "change_cut";
    indx_.stop_on_pickup = f == "stop" ? 1 : -1;
    indx_.no_heat_tools = {indx_.tool_count - 1};
    indx_.spool_ids.clear();
    for (int i = 0; i < indx_.tool_count; ++i) {
        indx_.spool_ids.push_back(i + 1);
        // Tool 0 is the reference every other tool is measured against.
        indx_.offsets.push_back({0.1 * i, -0.05 * i, 0.02 * i});
    }
    static const std::array<std::pair<const char*, const char*>, 4> kRecords = {
        {{"PLA", "ff6a13"}, {"PETG", "1e88e5"}, {"ABS", "2e2e2e"}, {"PLA", "43a047"}}};
    for (int i = 0; i < indx_.tool_count; ++i) {
        // The pen (the last tool) and the tools past the seeded ones are empty.
        const bool seeded = i < static_cast<int>(kRecords.size()) && i != indx_.tool_count - 1;
        indx_.tool_records.emplace_back(seeded ? kRecords[static_cast<size_t>(i)].first : "",
                                        seeded ? kRecords[static_cast<size_t>(i)].second : "");
    }
    spdlog::info("[MoonrakerClientMock] INDX mock: {} tools, fault={}, spool macros={}, "
                 "indx_api={}",
                 indx_.tool_count, f.empty() ? "none" : f, indx_.spool_macros, indx_.screen_api);
}

void MoonrakerClientMock::Impl::IndxRig::append_indx_objects(nlohmann::json& objects) const {
    std::lock_guard<std::mutex> lock(indx_mutex_);
    if (!indx_.kalico) {
        objects.push_back("indx");
    }
    if (indx_.screen_api) {
        objects.push_back("indx_api");
    }
    objects.push_back("save_variables");
    objects.push_back("load_cell_probe");
    for (const char* macro :
         {"TOOL_POSITIONS", "_TOOLCHANGE_VARS", "PARK_TOOL", "LOAD_FILAMENT", "SET_TOOL_FILAMENT",
          "TOOL_STATUS", "MANUAL_TOOL_REMOVE", "MANUAL_TOOL_SEAT", "MODE_STEALTH", "MODE_NORMAL",
          "MODE_SPORT", "TC_CYCLE_ALL"}) {
        objects.push_back(std::string("gcode_macro ") + macro);
    }
    // The Suite's CHANGE_TOOL is a command its indx_api registers, not a macro.
    if (!indx_.unrecognized && !indx_.screen_api) {
        objects.push_back("gcode_macro CHANGE_TOOL");
    }
    if (indx_.screen_api) {
        objects.push_back("gcode_macro MODE_RACE");
        objects.push_back("gcode_macro INDX_SET_SPOOL");
        objects.push_back("gcode_macro INDX_SET_MATERIAL");
        objects.push_back("gcode_macro _INDX_FIL_LOAD");
    }
    for (int i = 0; i < indx_.tool_count; ++i) {
        objects.push_back("gcode_macro T" + std::to_string(i));
    }
}

nlohmann::json MoonrakerClientMock::Impl::IndxRig::indx_config_sections() const {
    std::lock_guard<std::mutex> lock(indx_mutex_);
    nlohmann::json config = nlohmann::json::object();
    config["indx"] = {{"mcu", "indxmcu"}};
    config["gcode_macro TOOL_POSITIONS"] = {
        {"variable_tool_count", std::to_string(indx_.tool_count)}};
    for (int i = 0; i < indx_.tool_count; ++i) {
        std::string gcode = "CHANGE_TOOL TOOL=" + std::to_string(i);
        if (indx_.spool_macros) {
            gcode = "SET_ACTIVE_SPOOL ID={printer['gcode_macro T" + std::to_string(i) +
                    "'].spool_id}\n" + gcode;
        }
        config["gcode_macro T" + std::to_string(i)] = {{"gcode", gcode}};
    }
    // Spelled as the generic mock macro is, so the merge replaces it.
    config["gcode_macro load_filament"] = {
        {"gcode", "{% set t = params.TOOL|int %}\n{% set type = params.TYPE|default('') %}\n"
                  "{% set temp = params.TEMP|default(0) %}\nCHANGE_TOOL TOOL={t}"}};
    if (indx_.screen_api) {
        config["gcode_macro _INDX_FIL_LOAD"] = {
            {"gcode", "{% set t = params.TOOL|int %}\n"
                      "{% set measure = params.MEASURE|default(0)|int %}\nCHANGE_TOOL TOOL={t}"}};
    }
    return config;
}

nlohmann::json MoonrakerClientMock::Impl::IndxRig::indx_screen_json() const {
    // The Suite's screen.actions, with the hints its status gives for the
    // clear cases. Caller holds indx_mutex_.
    const auto hint = [](const std::string& why) {
        return nlohmann::json{{"allowed", why.empty()},
                              {"why", why.empty() ? nlohmann::json() : nlohmann::json(why)}};
    };
    const auto no_heat = [this](int t) {
        return std::count(indx_.no_heat_tools.begin(), indx_.no_heat_tools.end(), t) > 0;
    };
    std::string dock_why;
    if (indx_.change_cut) {
        dock_why = "A tool change was cut off: check the head first.";
    } else if (indx_.seat_suspect >= 0) {
        dock_why = "T" + std::to_string(indx_.seat_suspect) + // DISPLAY_NUMBERING_OK: INDX's text
                   " may be half on the head";
    } else if (!indx_.docks_calibrated) {
        dock_why = "A dock is not measured yet";
    }
    const auto action = [&](const char* cmd, nlohmann::json confirmed, const std::string& why) {
        nlohmann::json a = hint(why);
        a["cmd"] = cmd;
        a["confirmed"] = std::move(confirmed);
        a["per_tool"] = false;
        return a;
    };
    const auto per_tool = [&](nlohmann::json a, const std::string& heat_why) {
        a["per_tool"] = true;
        a["tools"] = nlohmann::json::object();
        if (!heat_why.empty()) {
            for (int t : indx_.no_heat_tools) {
                a["tools"][std::to_string(t)] = hint(heat_why);
            }
        }
        return a;
    };
    nlohmann::json actions = nlohmann::json::object();
    actions["change"] = per_tool(action("T{tool}", "T{tool}", dock_why), "");
    actions["park"] =
        action("PARK_TOOL", "PARK_TOOL", indx_.active_tool < 0 ? "No tool on the head" : dock_why);
    actions["load"] = per_tool(action("INDX_LOAD TOOL={tool} TYPE={type}",
                                      "LOAD_FILAMENT TOOL={tool} TYPE={type}", dock_why),
                               "This tool has no heating");
    actions["unload"] =
        per_tool(action("INDX_UNLOAD TOOL={tool}", "INDX_UNLOAD TOOL={tool} CONFIRM=1", dock_why),
                 "This tool has no heating");
    actions["seat_by_hand"] =
        per_tool(action("INDX_SEAT_TOOL_BY_HAND TOOL={tool}", nullptr, ""), "");
    actions["release_by_hand"] =
        action("INDX_RELEASE_TOOL_BY_HAND", "INDX_RELEASE_TOOL_BY_HAND CONFIRM=1", "");
    actions["test_all_tools"] = action("INDX_TEST_ALL_TOOLS", "INDX_TEST_ALL_TOOLS", dock_why);
    actions["heater_cal"] = action("INDX_CAL_HEATER", "INDX_CAL_HEATER CONFIRM=1", "");
    actions["fan_cal"] = action("INDX_CAL_FAN", "INDX_CAL_FAN CONFIRM=1", "");
    nlohmann::json speed = action("MODE_{mode}", "MODE_{mode} CONFIRM=1", "");
    speed["modes"] = nlohmann::json::object();
    actions["speed"] = std::move(speed);
    std::string heat_why;
    if (indx_.active_tool < 0) {
        heat_why = "No tool on the head";
    } else if (no_heat(indx_.active_tool)) {
        heat_why = "T" + std::to_string(indx_.active_tool) + // DISPLAY_NUMBERING_OK: INDX's text
                   " has no heating";
    }
    actions["heat"] =
        action("INDX_SET_TEMP TARGET={temp}", "INDX_SET_TEMP TARGET={temp}", heat_why);
    actions["setup"] = action("INDX_SETUP", nullptr, "");
    actions["support_bundle"] = action("INDX_SUPPORT_BUNDLE", "INDX_SUPPORT_BUNDLE", "");
    actions["status"] = action("INDX_STATUS", "INDX_STATUS", "");

    nlohmann::json offsets = nlohmann::json::array();
    for (const auto& o : indx_.offsets) {
        offsets.push_back({{"x", o[0]}, {"y", o[1]}, {"z", o[2]}});
    }
    return {{"seat_suspect", indx_.seat_suspect},
            {"docks_calibrated", indx_.docks_calibrated},
            {"latch", indx_.toolhead_state == 0 ? "locked" : "open"},
            {"speed_mode", indx_.mode},
            {"speed_modes", {"stealth", "normal", "sport", "race"}},
            {"toolchange_count", indx_.toolchange_count},
            {"offsets", offsets},
            {"global_z_offset", indx_.global_z},
            {"homed", true},
            {"printing", false},
            {"actions", actions}};
}

nlohmann::json MoonrakerClientMock::Impl::IndxRig::indx_status_json() const {
    std::lock_guard<std::mutex> lock(indx_mutex_);
    nlohmann::json status = nlohmann::json::object();
    nlohmann::json variables = {{"active_tool", indx_.active_tool},
                                {"toolchange_count", indx_.toolchange_count},
                                {"seat_suspect", indx_.seat_suspect},
                                {"toolhead_state", indx_.toolhead_state},
                                {"global_z_offset", indx_.global_z}};
    for (size_t i = 0; i < indx_.offsets.size(); ++i) {
        const std::string prefix = "t" + std::to_string(i) + "_offset_";
        variables[prefix + "x"] = indx_.offsets[i][0];
        variables[prefix + "y"] = indx_.offsets[i][1];
        variables[prefix + "z"] = indx_.offsets[i][2];
    }
    status["save_variables"] = {{"variables", variables}};
    nlohmann::json tools = nlohmann::json::array();
    for (int i = 0; i < indx_.tool_count; ++i) {
        tools.push_back({{"x", 45.0 * i}, {"dock_y", -26.0}});
    }
    status["gcode_macro TOOL_POSITIONS"] = {
        {"tool_count", indx_.tool_count},
        {"tools", tools},
        {"no_heat_tools", indx_.no_heat_tools},
        {"docks_calibrated", indx_.screen_api ? false : indx_.docks_calibrated}};
    if (indx_.screen_api) {
        nlohmann::json records = nlohmann::json::array();
        for (int i = 0; i < indx_.tool_count; ++i) {
            const auto& [material, color] = indx_.tool_records[static_cast<size_t>(i)];
            std::string state = "docked";
            if (i == indx_.seat_suspect || (indx_.change_cut && i == indx_.active_tool)) {
                state = "attention";
            } else if (i == indx_.active_tool) {
                state = "on_head";
            }
            records.push_back(
                {{"state", state},
                 {"loaded", !material.empty()},
                 {"material", material.empty() ? nlohmann::json() : nlohmann::json(material)},
                 {"color", color.empty() ? nlohmann::json() : nlohmann::json(color)},
                 {"nozzle", 0.4},
                 {"dock_present", nullptr}});
        }
        status["indx_api"] = {{"api", 1},
                              {"api_minor", 2},
                              {"tools", records},
                              {"stop", indx_.stop},
                              {"last_pickup", nullptr},
                              {"last_park", nullptr},
                              {"screen", indx_screen_json()}};
        for (const auto& [t, id] : indx_.saved_spools) {
            variables["t" + std::to_string(t) + "_spool"] = id;
        }
        status["save_variables"] = {{"variables", variables}};
    }
    status["gcode_macro _TOOLCHANGE_VARS"] = {{"toolhead_state", indx_.toolhead_state},
                                              {"mode", indx_.mode}};
    status["gcode_macro LOAD_FILAMENT"] = {
        {"filament_presets",
         {{"PLA", {{"temp", 210}, {"density", 1.24}, {"hc", 1.80}}},
          {"PETG", {{"temp", 240}, {"density", 1.27}, {"hc", 1.30}}},
          {"ABS", {{"temp", 245}, {"density", 1.04}, {"hc", 1.40}}},
          {"ASA", {{"temp", 250}, {"density", 1.07}, {"hc", 1.40}}},
          {"PA", {{"temp", 260}, {"density", 1.14}, {"hc", 1.70}}},
          {"PC", {{"temp", 270}, {"density", 1.20}, {"hc", 1.20}}},
          {"TPU", {{"temp", 230}, {"density", 1.21}, {"hc", 1.80}, {"speed", 2.0}}}}}};
    for (int i = 0; i < indx_.tool_count; ++i) {
        nlohmann::json t = {{"active", i == indx_.active_tool}};
        if (indx_.spool_macros) {
            t["spool_id"] = indx_.spool_ids[static_cast<size_t>(i)];
        }
        status["gcode_macro T" + std::to_string(i)] = t;
    }
    return status;
}

void MoonrakerClientMock::Impl::IndxRig::publish_indx_if_changed() {
    nlohmann::json frame = indx_status_json();
    {
        std::lock_guard<std::mutex> lock(indx_mutex_);
        if (frame == indx_published_) {
            return;
        }
        indx_published_ = frame;
    }
    owner_.dispatch_status_update(frame);
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::IndxRig::gcode_indx(const std::string& gcode) {
    const size_t token_end = gcode.find_first_of(" \t");
    // Klipper reads a command name in any case.
    const std::string cmd = helix::text_io::to_upper(gcode.substr(0, token_end));
    auto refuse = [this](const std::string& message) {
        spdlog::warn("[MoonrakerClientMock] INDX gcode rejected: {}", message);
        owner_.dispatch_gcode_response("!! " + message);
        std::lock_guard<std::mutex> lock(owner_.gcode_error_mutex_);
        owner_.last_gcode_error_ = message;
        return 1;
    };

    // INDX's own M104/M109 heat only a mounted tool that has a hotend, and a
    // direct SET_HEATER_TEMPERATURE on the coil is refused the same way here,
    // so a missing gate in the screen shows as a target that never moves.
    const bool heat_cmd = cmd == "M104" || cmd == "M109" ||
                          (cmd == "SET_HEATER_TEMPERATURE" && param(gcode, "HEATER") == "extruder");
    if (heat_cmd) {
        const std::string value =
            cmd == "SET_HEATER_TEMPERATURE" ? param(gcode, "TARGET") : mcode_param(gcode, 'S');
        const double target = helix::text_io::parse_leading<double>(value).value_or(0.0);
        std::lock_guard<std::mutex> lock(indx_mutex_);
        const bool no_heat = std::count(indx_.no_heat_tools.begin(), indx_.no_heat_tools.end(),
                                        indx_.active_tool) > 0;
        if (target > 0 && (indx_.active_tool < 0 || no_heat)) {
            spdlog::info("[MoonrakerClientMock] INDX: {} {:.0f}: {}, not heating", cmd, target,
                         indx_.active_tool < 0 ? "no tool on the head" : "tool has no hotend");
            return 0;
        }
        return std::nullopt;
    }
    // The Suite's heat action: INDX's heat rules, then the extruder target.
    if (cmd == "INDX_SET_TEMP") {
        const std::string value = param(gcode, "TARGET");
        const auto target = helix::text_io::parse_leading<double>(value);
        if (!target) {
            return refuse("INDX_SET_TEMP: TARGET=");
        }
        std::string why;
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            const bool no_heat = std::count(indx_.no_heat_tools.begin(), indx_.no_heat_tools.end(),
                                            indx_.active_tool) > 0;
            if (*target > 0 && indx_.active_tool < 0) {
                why = "INDX: no tool on the head";
            } else if (*target > 0 && no_heat) {
                why = "INDX: T" +
                      std::to_string(indx_.active_tool) + // DISPLAY_NUMBERING_OK: INDX's text
                      " has no heating";
            }
        }
        if (!why.empty()) {
            return refuse(why);
        }
        return owner_.gcode_heater_temperature("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=" +
                                               value);
    }

    // What every macro that docks refuses on. Caller holds indx_mutex_.
    auto dock_refusal = [this]() -> std::string {
        if (indx_.seat_suspect >= 0) {
            return "T" +
                   std::to_string(
                       indx_.seat_suspect) + // DISPLAY_NUMBERING_OK: Klipper macro error text
                   " may be half seated on the head";
        }
        if (!indx_.docks_calibrated) {
            return "INDX: the dock positions are not calibrated yet";
        }
        return {};
    };
    if (cmd == "INDX_SET_SPOOL") {
        const auto t = helix::text_io::parse_leading<int>(param(gcode, "TOOL"));
        const auto id = helix::text_io::parse_leading<int>(param(gcode, "ID"));
        if (!t || !id || *id < 0) {
            return refuse("INDX_SET_SPOOL: TOOL= and ID=");
        }
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            indx_.saved_spools[*t] = *id;
        }
        publish_indx_if_changed();
        return 0;
    }
    if (cmd == "INDX_SET_MATERIAL") {
        const auto t = helix::text_io::parse_leading<int>(param(gcode, "TOOL"));
        const std::string type = helix::text_io::to_upper(param(gcode, "TYPE"));
        std::string color = helix::text_io::to_lower(param(gcode, "COLOR"));
        if (!t || type.empty()) {
            return refuse("Usage: INDX_SET_MATERIAL TOOL=<n> TYPE=<PLA|PETG|...|NONE> [TEMP=] "
                          "[COLOR=rrggbb]");
        }
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            if (*t < 0 || *t >= static_cast<int>(indx_.tool_records.size())) {
                return refuse("INDX_SET_MATERIAL: no such tool");
            }
            auto& record = indx_.tool_records[static_cast<size_t>(*t)];
            if (type == "NONE") {
                record = {"", ""};
            } else {
                record.first = type;
                if (color.size() == 6) {
                    record.second = color;
                }
            }
        }
        publish_indx_if_changed();
        return 0;
    }
    if (cmd == "INDX_LOAD") {
        // INDX's question before a load into a tool with a material recorded.
        const int t = helix::text_io::parse_leading<int>(param(gcode, "TOOL")).value_or(-1);
        const std::string name = "T" + std::to_string(t); // DISPLAY_NUMBERING_OK: INDX's text
        std::string type;
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            if (t < 0 || t >= static_cast<int>(indx_.tool_records.size())) {
                return refuse("INDX_LOAD: no such tool");
            }
            type = indx_.tool_records[static_cast<size_t>(t)].first;
        }
        const std::string again = "LOAD_FILAMENT TOOL=" + std::to_string(t) +
                                  " TYPE=" + param(gcode, "TYPE") + " RELOAD=1";
        for (const std::string& line :
             {"prompt_begin " + name + " Holds " + type,
              "prompt_text " + name + " has " + type +
                  " recorded, and a load is for an empty tool. Nothing moved.",
              "prompt_button Unload " + name + " first|INDX_UNLOAD TOOL=" + std::to_string(t) +
                  " CONFIRM=1|primary",
              "prompt_button Load anyway|" + again + "|warning", std::string("prompt_show")}) {
            owner_.dispatch_gcode_response("// action:" + line);
        }
        return 0;
    }
    if (cmd == "INDX_UNLOAD") {
        const auto t = helix::text_io::parse_leading<int>(param(gcode, "TOOL"));
        if (!t) {
            return refuse("INDX_UNLOAD: TOOL=");
        }
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            if (auto reason = dock_refusal(); !reason.empty()) {
                return refuse(reason);
            }
        }
        run_indx_change(*t, 0.0);
        owner_.dispatch_gcode_response("INDX: T" + std::to_string(*t) + " unloaded");
        return 0;
    }
    if (cmd == "TC_CYCLE_ALL" || cmd == "INDX_TEST_ALL_TOOLS") {
        int count = 0;
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            if (auto reason = dock_refusal(); !reason.empty()) {
                return refuse(reason);
            }
            count = indx_.tool_count;
        }
        for (int t = 0; t < count; ++t) {
            run_indx_change(t, 0.0);
        }
        run_indx_change(-1, 0.0);
        spdlog::info("[MoonrakerClientMock] INDX TC_CYCLE_ALL: cycled {} tools", count);
        return 0;
    }

    int tool = tool_command(cmd);
    if (cmd == "CHANGE_TOOL" || cmd == "LOAD_FILAMENT") {
        tool = helix::text_io::parse_leading<int>(param(gcode, "TOOL")).value_or(-1);
        if (tool < 0) {
            return refuse(cmd + " requires TOOL=<n>");
        }
    }
    const bool park = cmd == "PARK_TOOL";
    const bool seat_cmd = cmd == "MANUAL_TOOL_SEAT" || cmd == "INDX_SEAT_TOOL_BY_HAND";
    const bool release_cmd = cmd == "MANUAL_TOOL_REMOVE" || cmd == "INDX_RELEASE_TOOL_BY_HAND";
    if (seat_cmd || release_cmd) {
        std::lock_guard<std::mutex> lock(indx_mutex_);
        indx_.seat_suspect = -1;
        if (release_cmd) {
            indx_.active_tool = -1;
        } else if (auto t = helix::text_io::parse_leading<int>(param(gcode, "TOOL"))) {
            indx_.active_tool = *t;
        }
    }
    if (seat_cmd || release_cmd) {
        publish_indx_if_changed();
        return 0;
    }
    if (cmd == "MODE_STEALTH" || cmd == "MODE_NORMAL" || cmd == "MODE_SPORT" ||
        cmd == "MODE_RACE") {
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            indx_.mode = helix::text_io::to_lower(cmd.substr(5));
        }
        publish_indx_if_changed();
        return 0;
    }
    if (cmd == "SET_TOOL_FILAMENT") {
        for (const char* key : {"TOOL", "DENSITY", "HEAT_CAPACITY"}) {
            if (param(gcode, key).empty()) {
                return refuse(std::string("Error on 'SET_TOOL_FILAMENT': missing ") + key);
            }
        }
        spdlog::info("[MoonrakerClientMock] INDX: {}", gcode);
        return 0;
    }
    if (cmd == "INDX_SETUP") {
        owner_.dispatch_gcode_response("// INDX: setup asks before each step");
        return 0;
    }
    if (cmd == "INDX_SUPPORT_BUNDLE") {
        owner_.dispatch_gcode_response("// INDX: support bundle saved to ~/printer_data/logs");
        return 0;
    }
    if (cmd == "INDX_STATUS") {
        std::string line;
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            line = "// INDX: " + std::to_string(indx_.tool_count) + " tools, active " +
                   std::to_string(indx_.active_tool);
        }
        owner_.dispatch_gcode_response(line);
        return 0;
    }
    if (cmd == "INDX_CAL_HEATER" || cmd == "INDX_CAL_FAN") {
        // Without CONFIRM=1 INDX's guided step only asks (an action prompt)
        // and returns; with it, the step fetches a tool and settles the heater
        // itself.
        if (param(gcode, "CONFIRM") != "1") {
            owner_.dispatch_gcode_response("// INDX: " + cmd + " asks before it starts");
            return 0;
        }
        owner_.dispatch_gcode_response(
            cmd == "INDX_CAL_HEATER" ? "INDX calibration complete. Run SAVE_CONFIG to save the new "
                                       "parameters and restart."
                                     : "Run SAVE_CONFIG to save the new fan parameters.");
        return 0;
    }
    if (cmd == "INDX_CALIBRATE" || cmd == "INDX_FAN_CALIBRATE") {
        if (cmd == "INDX_CALIBRATE" && owner_.extruder_target_.load() > 0) {
            return refuse(
                "Cannot calibrate while the heater is active. Turn the heater off first.");
        }
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            if (indx_.active_tool < 0) {
                return refuse("No tool on the head");
            }
        }
        owner_.dispatch_gcode_response(
            cmd == "INDX_CALIBRATE" ? "INDX calibration complete. Run SAVE_CONFIG to save the new "
                                      "parameters and restart."
                                    : "Run SAVE_CONFIG to save the new fan parameters.");
        return 0;
    }
    if (tool < 0 && !park) {
        return std::nullopt;
    }

    double target = owner_.extruder_target_.load();
    if (cmd == "LOAD_FILAMENT") {
        // LOAD_FILAMENT heats to TEMP=, else its TYPE preset's load temperature.
        static const std::map<std::string, double> kPresetTemps = {
            {"PLA", 210}, {"PETG", 240}, {"ABS", 245}, {"ASA", 250},
            {"PA", 260},  {"PC", 270},   {"TPU", 230}};
        const auto preset = kPresetTemps.find(helix::text_io::to_upper(param(gcode, "TYPE")));
        target = helix::text_io::parse_leading<double>(param(gcode, "TEMP"))
                     .value_or(preset != kPresetTemps.end() ? preset->second : 0.0);
    }
    bool stop_published = false;
    std::string stop_reason;
    bool xyz_homed = false;
    {
        std::lock_guard<std::mutex> lock(owner_.homed_axes_mutex_);
        xyz_homed = owner_.homed_axes_.find("xyz") != std::string::npos;
    }
    {
        std::lock_guard<std::mutex> lock(indx_mutex_);
        if (cmd == "CHANGE_TOOL" && indx_.unrecognized) {
            return std::nullopt;
        }
        if (indx_.refuse_unhomed && !park && cmd != "LOAD_FILAMENT" && !xyz_homed) {
            return refuse("CHANGE_TOOL refused: XYZ is not homed. Inspect the printer and run "
                          "G28 deliberately before changing tools.");
        }
        if (auto reason = dock_refusal(); !reason.empty()) {
            return refuse(reason);
        }
        if (!park && tool == indx_.stop_on_pickup && indx_.screen_api) {
            // The seat check fails: INDX records the stop and refuses in the same words.
            const std::string reason =
                "T" + std::to_string(tool) + // DISPLAY_NUMBERING_OK: INDX's text
                " did not seat: the load cell read 212 g, under 380 g. Leave it in its dock "
                "and the head empty, then try again";
            indx_.stop = {{"reason", reason},
                          {"source", "indx"},
                          {"check", "seat"},
                          {"tool", indx_.active_tool},
                          {"time", 1765000000.0 + indx_.toolchange_count}};
            indx_published_ = nlohmann::json();
            stop_published = true;
            stop_reason = reason;
        }
        if (cmd == "LOAD_FILAMENT" && indx_.screen_api &&
            static_cast<size_t>(tool) < indx_.tool_records.size() &&
            !indx_.tool_records[static_cast<size_t>(tool)].first.empty() &&
            param(gcode, "RELOAD") != "1" && param(gcode, "MEASURE") != "1") {
            return refuse("LOAD_FILAMENT: T" +
                          std::to_string(tool) + // DISPLAY_NUMBERING_OK: INDX's text
                          " has " + indx_.tool_records[static_cast<size_t>(tool)].first +
                          " recorded, and a load is for an empty tool. Nothing moved.");
        }
        if (tool >= indx_.tool_count) {
            return refuse("T" +
                          std::to_string(tool) + // DISPLAY_NUMBERING_OK: Klipper macro error text
                          " is not configured");
        }
        if (park && indx_.active_tool < 0) {
            return 0;
        }
        if (!park && tool == indx_.active_tool && cmd != "LOAD_FILAMENT") {
            return 0;
        }
    }
    if (stop_published) {
        publish_indx_if_changed();
        return refuse(stop_reason);
    }

    // Klipper runs the macro to the end before the gcode call returns, so the
    // park and the pickup are both on the wire before this acks.
    run_indx_change(park ? -1 : tool, target);
    if (cmd == "LOAD_FILAMENT") {
        owner_.dispatch_gcode_response("LOAD_FILAMENT: T" + std::to_string(tool) + " loaded");
    }
    spdlog::info("[MoonrakerClientMock] INDX {}: {}", cmd, park ? "parking" : "changing tool");
    return 0;
}

void MoonrakerClientMock::Impl::IndxRig::run_indx_change(int tool, double target_c) {
    // The coil goes off before the head drives into a dock.
    owner_.set_extruder_target(0.0);
    bool parks = false;
    {
        std::lock_guard<std::mutex> lock(indx_mutex_);
        parks = indx_.active_tool >= 0 && tool != indx_.active_tool;
    }
    if (parks) {
        {
            std::lock_guard<std::mutex> lock(indx_mutex_);
            indx_.active_tool = -1;
            indx_.toolhead_state = 2;
        }
        publish_indx_if_changed();
    }
    if (tool < 0) {
        return;
    }
    bool heat = false;
    {
        std::lock_guard<std::mutex> lock(indx_mutex_);
        indx_.active_tool = tool;
        indx_.toolhead_state = 0;
        ++indx_.toolchange_count;
        heat = std::count(indx_.no_heat_tools.begin(), indx_.no_heat_tools.end(), tool) == 0 &&
               target_c > 0;
    }
    publish_indx_if_changed();
    if (heat) {
        owner_.set_extruder_target(target_c);
    }
}

bool MoonrakerClientMock::Impl::simulate_indx_blocking(
    const std::string& script, helix::SharedCallback<void(const nlohmann::json&)> success_cb,
    helix::SharedCallback<void(const MoonrakerError&)> error_cb) {
    if (!is_mock_indx()) {
        return false;
    }
    const std::string cmd =
        helix::text_io::to_upper(script.substr(0, script.find_first_of(" \t\n")));
    if (cmd != "INDX_CALIBRATE" && cmd != "INDX_FAN_CALIBRATE" && cmd != "TC_CYCLE_ALL" &&
        cmd != "INDX_CAL_HEATER" && cmd != "INDX_CAL_FAN" && cmd != "INDX_TEST_ALL_TOOLS") {
        return false;
    }
    if (gcode_script(script) != 0) {
        if (error_cb) {
            error_cb(
                MoonrakerError::json_rpc_error("printer.gcode.script", get_last_gcode_error()));
        }
        return true;
    }
    // A calibration heats to 200C and cools again, a cycle visits every dock:
    // minutes on the printer, seconds at --sim-speed 6.
    constexpr int kBlockingSimMs = 60000;
    play_console_steps(
        {}, static_cast<uint32_t>(std::max(1, sim_speed().shorten_wait_ms(kBlockingSimMs))),
        [success_cb = std::move(success_cb)] {
            if (success_cb) {
                success_cb(nlohmann::json::object());
            }
        });
    return true;
}

void MoonrakerClientMock::Impl::read_indx_knobs() {
    indx_rig_->read_indx_knobs();
}

void MoonrakerClientMock::Impl::append_indx_objects(nlohmann::json& objects) const {
    indx_rig_->append_indx_objects(objects);
}

nlohmann::json MoonrakerClientMock::Impl::indx_config_sections() const {
    return indx_rig_->indx_config_sections();
}

nlohmann::json MoonrakerClientMock::Impl::indx_status_json() const {
    return indx_rig_->indx_status_json();
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_indx(const std::string& gcode) {
    return indx_rig_->gcode_indx(gcode);
}
