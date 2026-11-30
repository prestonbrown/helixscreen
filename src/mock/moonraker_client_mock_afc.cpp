// SPDX-License-Identifier: GPL-3.0-or-later

// AFC on one Box Turtle (HELIX_MOCK_AMS=afc): the objects AFC-Klipper-Add-On
// publishes for `[AFC_BoxTurtle Turtle_1]` with four `[AFC_stepper laneN]`, one hub,
// one TurtleNeck buffer and one extruder, and the Python commands that change them,
// so real discovery builds the production AmsBackendAfc under --test. The shapes
// follow tests/fixtures/afc_*.json, captured from a real Box Turtle.
//
// HELIX_MOCK_AMS=afc_ace swaps the Box Turtle for an ACE Pro run through AFC DEV
// (`[AFC_ACE Ace_1]` over `[AFC_lane laneN]`, no buffer), whose unit object carries
// AFC_ACE.py's dryer and climate fields and which answers AFC_ACE_DRY /
// AFC_ACE_DRY_STOP. HELIX_MOCK_AMS=quattro_box and afc_bmcu run a Quattro Box or a
// BMCU the same way, as `[AFC_QuattroBox QuattroBox_1]` / `[AFC_BMCU BMCU_1]` over
// `[AFC_lane laneN]`, with the TurtleNeck buffer.

#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "mock_persona.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace helix;
using mock_internal::effective_mock_ams_env;

namespace {

constexpr int kMaxLanes = 8;

/// The Klipper names of the one AFC unit the mock runs.
struct UnitShape {
    const char* name;          ///< the unit's instance name
    const char* type;          ///< AFC.units' type token
    const char* object_prefix; ///< the unit object's Klipper prefix
    const char* lane_prefix;   ///< the lanes' Klipper prefix
    bool has_buffer;           ///< a TurtleNeck sits between hub and toolhead
};
constexpr UnitShape kBoxTurtle = {"Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ", true};
constexpr UnitShape kAce = {"Ace_1", "ACE", "AFC_ACE ", "AFC_lane ", false};
constexpr UnitShape kCfs = {"cfs_1", "CFS", "AFC_CFS ", "AFC_lane ", false};
// A TurtleNeck buffer belongs to the toolhead path, not the unit: these rigs carry one.
constexpr UnitShape kQuattroBox = {"QuattroBox_1", "Quattro_Box", "AFC_QuattroBox ", "AFC_lane ",
                                   true};
constexpr UnitShape kBmcu = {"BMCU_1", "BMCU", "AFC_BMCU ", "AFC_lane ", true};

/// The unit an AFC mock mode runs, nullptr for a mode that is not one.
const UnitShape* unit_shape_for(std::string_view mode) {
    struct Row {
        std::string_view mode;
        const UnitShape* shape;
    };
    static constexpr Row kRows[] = {
        {"afc", &kBoxTurtle},         {"box_turtle", &kBoxTurtle},
        {"boxturtle", &kBoxTurtle},   {"afc_ace", &kAce},
        {"afc-ace", &kAce},           {"afc_cfs", &kCfs},
        {"afc-cfs", &kCfs},           {"quattro_box", &kQuattroBox},
        {"quattrobox", &kQuattroBox}, {"afc_bmcu", &kBmcu},
        {"afc-bmcu", &kBmcu},
    };
    for (const Row& row : kRows) {
        if (row.mode == mode) {
            return row.shape;
        }
    }
    return nullptr;
}

/// A lane's filament as the mock loads it. Spools 1-3 mirror the mock Spoolman's;
/// the fourth lane is unlinked and weightless, the untracked-filament path.
struct LaneSpool {
    const char* name; ///< Spoolman's filament name, "" when unlinked
    const char* material;
    const char* color;
    int spool_id;  ///< 0 = not linked
    double weight; ///< < 0 = unknown
};
constexpr LaneSpool kLaneSpools[kMaxLanes] = {
    {"Jet Black", "PLA", "#1A1A2E", 1, 850.0},
    {"Silk Blue", "Silk PLA", "#26DCD9", 2, 750.0},
    {"Pop Blue", "ASA", "#00AEFF", 3, 500.0},
    {"", "PETG", "#FF6600", 0, -1.0},
    {"Fire Engine Red", "ABS", "#D20000", 4, 100.0},
    {"Signal Yellow", "PETG", "#F4E111", 5, 1000.0},
    {"Clear", "TPU", "#E8E8E8", 6, 600.0},
    {"Gray ASA", "ASA", "#8A949E", 7, 1000.0},
};

std::string lane_name(int lane) {
    return "lane" + std::to_string(lane + 1); // DISPLAY_NUMBERING_OK: AFC's lane object name
}

std::string tool_name(int number) {
    return "T" + std::to_string(number); // DISPLAY_NUMBERING_OK: AFC map wire value
}

/// The value after " KEY=" on a gcode line, empty when absent.
std::string param(const std::string& gcode, const char* key) {
    const std::string needle = std::string(" ") + key + "=";
    const size_t at = gcode.find(needle);
    if (at == std::string::npos) {
        return {};
    }
    const size_t start = at + needle.size();
    const size_t end = gcode.find_first_of(" \t", start);
    return gcode.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

} // namespace

bool MoonrakerClientMock::Impl::is_mock_afc_boxturtle() const {
    if (is_mock_reforge_afc()) {
        return false;
    }
    return unit_shape_for(effective_mock_ams_env()) != nullptr;
}

bool MoonrakerClientMock::Impl::is_mock_afc_ace() const {
    const std::string mode = effective_mock_ams_env();
    return mode == "afc_ace" || mode == "afc-ace";
}

namespace {
/// The unit the selected mode runs; the Box Turtle when no AFC mode is selected.
const UnitShape& unit_shape() {
    const UnitShape* shape = unit_shape_for(effective_mock_ams_env());
    return shape ? *shape : kBoxTurtle;
}
bool afc_cfs_mode() {
    const std::string mode = effective_mock_ams_env();
    return mode == "afc_cfs" || mode == "afc-cfs";
}
} // namespace

void MoonrakerClientMock::Impl::init_afc_boxturtle(int lanes) {
    const std::string mode = effective_mock_ams_env();
    const int real = helix::mock::mock_real_lane_count(mode, lanes);
    if (real != lanes) {
        spdlog::info("[MoonrakerClientMock] AFC mock {} is built with {} lanes; ignoring {} gates",
                     mode, real, lanes);
    }
    std::lock_guard<std::mutex> lock(afc_mutex_);
    afc_lanes_.clear();
    for (int i = 0; i < std::clamp(real, 1, kMaxLanes); ++i) {
        const LaneSpool& s = kLaneSpools[i];
        afc_lanes_.push_back(
            {s.name, s.material, s.color, s.spool_id, s.weight, i, true, "", 0, 0});
    }
    // HELIX_MOCK_AMS_FILL's "empty" and "ghost" lanes: no spool and nothing known about one,
    // or the spool taken out with its identity kept; a "prepfault" lane ran out past its prep
    // sensor with no lane to switch to; a "loadfault" lane stands in error short of its load
    // sensor, each named on its own line of AFC's message; a "toolfault" lane stops short of the
    // toolhead's post-gear sensor.
    int tooled_fault = -1;
    if (const char* fill = std::getenv("HELIX_MOCK_AMS_FILL")) {
        std::string_view rest(fill);
        for (size_t i = 0; !rest.empty() && i < afc_lanes_.size(); ++i) {
            const size_t comma = rest.find(',');
            const std::string_view item = rest.substr(0, comma);
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            if (item == "empty")
                afc_lanes_[i] = {"", "", "", 0, -1.0, -1, false, "", 0, 0};
            else if (item == "ghost")
                afc_lanes_[i].present = false;
            else if (item == "prepfault")
                afc_lanes_[i].fault = 1;
            else if (item == "loadfault")
                afc_lanes_[i].fault = 2;
            else if (item == "toolfault")
                afc_lanes_[i].fault = 3, tooled_fault = static_cast<int>(i);
        }
    }
    // A lane stopped short of the toolhead is the loaded one; otherwise lane 1, when it has a
    // spool.
    afc_loaded_ = tooled_fault >= 0 ? tooled_fault : (afc_lanes_.front().present ? 0 : -1);
    const char* ams_state = std::getenv("HELIX_MOCK_AMS_STATE");
    afc_hub_strand_ = ams_state && std::string_view(ams_state) == "hubstrand";
    afc_head_strand_ = ams_state && std::string_view(ams_state) == "headstrand";
    if (afc_hub_strand_ || afc_head_strand_)
        afc_loaded_ = -1;
}

void MoonrakerClientMock::Impl::append_afc_boxturtle_objects(nlohmann::json& objects) const {
    const UnitShape& unit = unit_shape();
    objects.push_back("AFC");
    objects.push_back(std::string(unit.object_prefix) + unit.name);
    if (unit.has_buffer) {
        objects.push_back(std::string("AFC_buffer ") + unit.name);
    }
    objects.push_back("AFC_extruder extruder");
    objects.push_back(std::string("AFC_hub ") + unit.name);
    std::lock_guard<std::mutex> lock(afc_mutex_);
    // The strand at the head is the question the unclaimed-toolhead prompt asks, and it offers
    // the bypass only where AFC drives one: the virtual bypass AFC makes without a switch.
    if (afc_head_strand_) {
        objects.push_back("filament_switch_sensor virtual_bypass");
    }
    for (size_t i = 0; i < afc_lanes_.size(); ++i) {
        objects.push_back(unit.lane_prefix + lane_name(static_cast<int>(i)));
    }
}

namespace {
// The TurtleNeck's state: HELIX_MOCK_BUFFER_STATE picks neutral, advancing or trailing.
const char* mock_turtleneck_state() {
    const char* env = std::getenv("HELIX_MOCK_BUFFER_STATE");
    const std::string v = env ? env : "";
    if (v == "neutral")
        return "Neutral";
    if (v == "advancing")
        return "Advancing";
    return "Trailing";
}
} // namespace

nlohmann::json MoonrakerClientMock::Impl::afc_boxturtle_status_json() const {
    const UnitShape& unit = unit_shape();
    const char* const kUnit = unit.name;
    std::vector<AfcLane> lanes;
    int loaded = -1;
    bool hub_strand = false;
    bool head_strand = false;
    std::string state;
    AfcAceDryer dryer;
    {
        std::lock_guard<std::mutex> lock(afc_mutex_);
        lanes = afc_lanes_;
        loaded = afc_loaded_;
        hub_strand = afc_hub_strand_ || afc_move_at_hub_;
        head_strand = afc_head_strand_;
        state = afc_state_;
        dryer = afc_ace_dryer_;
    }

    nlohmann::json names = nlohmann::json::array();
    for (size_t i = 0; i < lanes.size(); ++i) {
        names.push_back(lane_name(static_cast<int>(i)));
    }
    const nlohmann::json loaded_lane =
        loaded >= 0 ? nlohmann::json(lane_name(loaded)) : nlohmann::json(nullptr);
    // A faulted lane's sentence, as AFC words it, one line per lane. A toolhead fault stops
    // the loaded lane short of the post-gear sensor and puts AFC in error.
    std::string fault_message;
    bool tool_fault = false;
    for (size_t i = 0; i < lanes.size(); ++i) {
        if (lanes[i].fault == 3) {
            tool_fault = true;
            fault_message += (fault_message.empty() ? "" : "\n") + lane_name(static_cast<int>(i)) +
                             " filament failed to trigger post extruder gear toolhead sensor, "
                             "CHECK FILAMENT PATH";
            continue;
        }
        if (!lanes[i].fault)
            continue;
        // handle_prep_runout's form, which pauses the print.
        if (lanes[i].fault == 1) {
            fault_message += std::string(fault_message.empty() ? "" : "\n") +
                             "Runout triggered for lane " + lane_name(static_cast<int>(i)) +
                             " and runout lane is not setup to switch to another lane.\nPlease "
                             "manually load next spool into toolhead and then hit resume to "
                             "continue.";
            continue;
        }
        // handle_lane_failure's form: the lane goes to Error and its name leads the sentence.
        fault_message += (fault_message.empty() ? "" : "\n") + lane_name(static_cast<int>(i)) +
                         " Current lane not loaded, LOAD TRIGGER NOT TRIGGERED";
    }

    nlohmann::json out;
    out["AFC"] = {
        {"version", "1.2.0"},
        {"current_load", loaded_lane},
        {"current_lane", nullptr},
        {"next_lane", nullptr},
        {"current_state", state},
        {"current_toolchange", 0},
        {"number_of_toolchanges", 0},
        {"spoolman", nullptr},
        {"td1_present", false},
        {"lane_data_enabled", false},
        {"error_state", tool_fault},
        {"bypass_state", false},
        {"quiet_mode", false},
        {"position_saved", false},
        {"units", {std::string(unit.type) + " " + kUnit}},
        {"lanes", names},
        {"extruders", {"extruder"}},
        {"hubs", {kUnit}},
        {"buffers", unit.has_buffer ? nlohmann::json::array({kUnit}) : nlohmann::json::array()},
        {"message", {{"message", fault_message}, {"type", fault_message.empty() ? "" : "error"}}},
        {"led_state", true}};
    nlohmann::json unit_object = {{"lanes", names},
                                  {"extruders", {"extruder"}},
                                  {"hubs", {kUnit}},
                                  {"buffers", out["AFC"]["buffers"]}};
    if (is_mock_afc_ace()) {
        // AFC_ACE.py get_status: the ACE's own dryer and climate readings.
        unit_object["ace_connected"] = true;
        unit_object["ace_status"] = "ready";
        unit_object["ace_dryer"] = dryer.status;
        unit_object["ace_dryer_target"] = dryer.target_c;
        unit_object["ace_dryer_duration"] = dryer.duration_min;
        // The firmware states the time left in seconds.
        unit_object["ace_dryer_remain"] = dryer.remain_min * 60;
        unit_object["ace_temp"] = dryer.status == "stop" ? 27.5 : 47.0;
        unit_object["ace_humidity"] = 21.0;
        // Every spool in the mock carries an RFID tag the ACE has read.
        nlohmann::json slots = nlohmann::json::array();
        for (size_t i = 0; i < lanes.size(); ++i) {
            const AfcLane& l = lanes[i];
            // The mock's own colors, all "#RRGGBB".
            const auto rgb = static_cast<uint32_t>(
                l.color.size() == 7 ? std::strtoul(l.color.c_str() + 1, nullptr, 16) : 0);
            slots.push_back({{"index", static_cast<int>(i)},
                             {"status", l.present ? "ready" : "empty"},
                             {"rfid", l.present ? 2 : 0},
                             {"sku", ""},
                             {"material", l.present ? l.material : ""},
                             {"uid", ""},
                             {"color", {(rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF}}});
        }
        unit_object["ace_slots"] = std::move(slots);
    }
    if (afc_cfs_mode()) {
        // AFC_CFS.py get_status: each lane's slot letter and decoded tag.
        nlohmann::json cfs_lanes = nlohmann::json::object();
        for (size_t i = 0; i < lanes.size(); ++i) {
            const AfcLane& l = lanes[i];
            std::string hex = l.color.size() > 1 ? l.color.substr(1) : "";
            nlohmann::json tag = l.present ? nlohmann::json{{"material", l.material},
                                                            {"color", hex},
                                                            {"weight", 1000},
                                                            {"spool_id", nullptr}}
                                           : nlohmann::json(nullptr);
            cfs_lanes[lane_name(static_cast<int>(i))] = {
                {"slot", std::string(1, static_cast<char>('A' + i))},
                {"present", l.present},
                {"tag", tag}};
        }
        unit_object["cfs"] = {{"online", true}, {"lanes", cfs_lanes}};
    }
    out[std::string(unit.object_prefix) + kUnit] = std::move(unit_object);
    out[std::string("AFC_hub ") + kUnit] = {{"state", loaded >= 0 || hub_strand},
                                            {"afc_bowden_length", 1285.0},
                                            {"cut", false},
                                            {"lanes", names}};
    if (unit.has_buffer) {
        out[std::string("AFC_buffer ") + kUnit] = {{"enabled", true},
                                                   {"fault_detection_enabled", false},
                                                   {"distance_to_fault", nullptr},
                                                   {"lanes", names},
                                                   {"state", mock_turtleneck_state()}};
    }
    out["AFC_extruder extruder"] = {{"buffer", nullptr},
                                    {"lane_loaded", loaded_lane},
                                    {"lanes", names},
                                    {"tool_start", "EBBCan:gpio6"},
                                    {"tool_start_status", loaded >= 0 || head_strand},
                                    {"tool_end", "EBBCan:gpio24"},
                                    {"tool_end_status", loaded >= 0 && !tool_fault},
                                    {"tool_stn", 42.0},
                                    {"tool_stn_unload", 90.0}};

    for (size_t i = 0; i < lanes.size(); ++i) {
        const AfcLane& l = lanes[i];
        const bool tooled = static_cast<int>(i) == loaded;
        out[unit.lane_prefix + lane_name(static_cast<int>(i))] = {
            {"name", lane_name(static_cast<int>(i))},
            {"unit", kUnit},
            {"hub", kUnit},
            {"extruder", "extruder"},
            {"buffer", unit.has_buffer ? nlohmann::json(kUnit) : nlohmann::json(nullptr)},
            {"buffer_status", tooled ? nlohmann::json("Trailing") : nlohmann::json(nullptr)},
            {"lane", static_cast<int>(i) + 1},
            {"map", l.map >= 0 ? nlohmann::json(tool_name(l.map)) : nlohmann::json(nullptr)},
            {"load", l.present},
            {"prep", l.present && l.fault != 1},
            {"tool_loaded", tooled},
            {"loaded_to_hub", tooled},
            {"material", l.material},
            {"spool_id", l.spool_id > 0 ? nlohmann::json(l.spool_id) : nlohmann::json(nullptr)},
            {"color", l.color},
            {"weight", l.weight >= 0.0 ? nlohmann::json(l.weight) : nlohmann::json(nullptr)},
            {"initial_weight", l.weight >= 0.0 ? nlohmann::json(1000.0) : nlohmann::json(nullptr)},
            {"filament_name", l.name},
            {"spool_vendor", l.vendor},
            {"extruder_temp",
             l.extruder_temp > 0 ? nlohmann::json(l.extruder_temp) : nlohmann::json(nullptr)},
            {"bed_temp", l.bed_temp > 0 ? nlohmann::json(l.bed_temp) : nlohmann::json(nullptr)},
            {"runout_lane", nullptr},
            {"filament_status", tooled ? "In Tool" : (l.present ? "Ready" : "Not Ready")},
            {"status", l.fault == 1 || l.fault == 2 ? "Error"
                       : tooled                     ? "Tooled"
                                                    : (l.present ? "Loaded" : "None")},
            {"dist_hub", 194.57},
            {"td1_color", ""},
            {"td1_td", ""},
            {"td1_scan_time", ""}};
    }
    return out;
}

nlohmann::json MoonrakerClientMock::Impl::afc_status_json() const {
    if (is_mock_reforge_afc()) {
        return reforge_afc_status_json();
    }
    if (is_mock_afc_boxturtle()) {
        return afc_boxturtle_status_json();
    }
    return nlohmann::json::object();
}

void MoonrakerClientMock::Impl::afc_move(int lane, const char* state) {
    // AFC reports the operation, then the lane at rest in the toolhead.
    {
        std::lock_guard<std::mutex> lock(afc_mutex_);
        afc_state_ = state;
    }
    dispatch_status_update({{"AFC", {{"current_state", state}}}});
    std::vector<helix::SharedCallback<void()>> steps;
    uint32_t interval = 1500;
    if (std::getenv("HELIX_MOCK_AFC_SLOW_MOVES")) {
        // Slow enough to watch: a load's filament reaches the hub, then spends the bowden.
        interval = 2000;
        steps.push_back([this, lane] {
            if (lane < 0)
                return;
            {
                std::lock_guard<std::mutex> lock(afc_mutex_);
                afc_move_at_hub_ = true;
            }
            dispatch_status_update(afc_boxturtle_status_json());
        });
        for (int i = 0; i < 3; ++i)
            steps.push_back([] {});
    }
    play_console_steps(std::move(steps), interval, [this, lane] {
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            afc_loaded_ = lane;
            afc_move_at_hub_ = false;
            afc_state_ = "Idle";
        }
        spdlog::info("[MoonrakerClientMock] AFC: {} in the toolhead",
                     lane >= 0 ? lane_name(lane) : std::string("nothing"));
        dispatch_status_update(afc_boxturtle_status_json());
    });
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_afc_boxturtle(const std::string& gcode) {
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t\r\n"));

    // The lane a LANE= parameter names, -1 when it names none.
    const auto lane_param = [&]() -> int {
        const std::string name = param(gcode, "LANE");
        std::lock_guard<std::mutex> lock(afc_mutex_);
        for (size_t i = 0; i < afc_lanes_.size(); ++i) {
            if (name == lane_name(static_cast<int>(i))) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto reject = [&](const std::string& message) -> GcodeResult {
        dispatch_gcode_response("!! " + message);
        std::lock_guard<std::mutex> lock(gcode_error_mutex_);
        last_gcode_error_ = message;
        return 1;
    };
    // SET_* edits one field of the named lane and republishes it.
    const auto edit = [&](auto&& apply) -> GcodeResult {
        const int lane = lane_param();
        if (lane < 0) {
            return reject("AFC: " + gcode + " names no lane");
        }
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            apply(afc_lanes_[lane]);
        }
        dispatch_status_update(afc_boxturtle_status_json());
        return 0;
    };

    if (cmd == "TOOL_LOAD" || cmd == "CHANGE_TOOL") {
        const int lane = lane_param();
        if (lane < 0) {
            return reject("AFC: " + gcode + " names no lane");
        }
        if (afc_hub_strand_) {
            return reject(lane_name(lane) + " Hub not clear when trying to load.");
        }
        afc_move(lane, "Loading");
        return 0;
    }
    if (cmd.size() >= 2 && cmd[0] == 'T' &&
        cmd.find_first_not_of("0123456789", 1) == std::string::npos) {
        // AFC owns T<n> and resolves it through the lane map.
        const auto number = text_io::parse_leading<int>(cmd.substr(1));
        int lane = -1;
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            for (size_t i = 0; i < afc_lanes_.size(); ++i) {
                if (number && afc_lanes_[i].map == *number) {
                    lane = static_cast<int>(i);
                }
            }
        }
        if (lane < 0) {
            return reject("AFC: " + cmd + " is mapped to no lane");
        }
        afc_move(lane, "Loading");
        return 0;
    }
    if (cmd == "TOOL_UNLOAD") {
        afc_move(-1, "Unloading");
        return 0;
    }
    if (cmd == "SET_MATERIAL") {
        const std::string material = param(gcode, "MATERIAL");
        return edit([&](AfcLane& l) { l.material = material; });
    }
    if (cmd == "SET_COLOR") {
        std::string color = param(gcode, "COLOR");
        if (!color.empty() && color[0] != '#') {
            color.insert(0, "#");
        }
        return edit([&](AfcLane& l) { l.color = color; });
    }
    if (cmd == "SET_WEIGHT") {
        const double weight = text_io::parse_leading<double>(param(gcode, "WEIGHT")).value_or(0.0);
        return edit([&](AfcLane& l) { l.weight = weight; });
    }
    if (cmd == "SET_SPOOL_ID") {
        const int id = text_io::parse_leading<int>(param(gcode, "SPOOL_ID")).value_or(0);
        return edit([&](AfcLane& l) {
            l.spool_id = id;
            if (id <= 0) {
                l.name.clear();
            }
        });
    }
    if (cmd == "SET_MAP") {
        const std::string map = param(gcode, "MAP");
        const auto number = map.size() > 1 && (map[0] == 'T' || map[0] == 't')
                                ? text_io::parse_leading<int>(map.substr(1))
                                : std::nullopt;
        if (!number) {
            return reject("AFC: " + gcode + " names no tool");
        }
        return edit([&](AfcLane& l) { l.map = *number; });
    }
    if (cmd == "AFC_SET_SPOOL_TEMP") {
        const auto extruder = text_io::parse_leading<int>(param(gcode, "EXTRUDER_TEMP"));
        const auto bed = text_io::parse_leading<int>(param(gcode, "BED_TEMP"));
        return edit([&](AfcLane& l) {
            l.extruder_temp = extruder.value_or(l.extruder_temp);
            l.bed_temp = bed.value_or(l.bed_temp);
        });
    }
    if (cmd == "SET_FILAMENT_INFO") {
        // A value AFC reads with gcmd.get(): quoted on the wire, absent leaves it.
        const auto quoted = [&](const char* key) -> std::optional<std::string> {
            const std::string needle = std::string(" ") + key + "=";
            const size_t at = gcode.find(needle);
            if (at == std::string::npos) {
                return std::nullopt;
            }
            size_t start = at + needle.size();
            if (start < gcode.size() && gcode[start] == '"') {
                const size_t end = gcode.find('"', start + 1);
                return gcode.substr(start + 1,
                                    end == std::string::npos ? std::string::npos : end - start - 1);
            }
            return param(gcode, key);
        };
        const auto vendor = quoted("VENDOR");
        const auto name = quoted("NAME");
        return edit([&](AfcLane& l) {
            l.vendor = vendor.value_or(l.vendor);
            l.name = name.value_or(l.name);
        });
    }
    if (cmd == "AFC_ACE_DRY" || cmd == "AFC_ACE_DRY_STOP") {
        if (!is_mock_afc_ace() || param(gcode, "UNIT") != kAce.name) {
            return reject("AFC: " + gcode + " names no ACE unit");
        }
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            if (cmd == "AFC_ACE_DRY_STOP") {
                afc_ace_dryer_.status = "stop";
                afc_ace_dryer_.remain_min = 0;
            } else {
                afc_ace_dryer_.status = "drying";
                afc_ace_dryer_.target_c =
                    text_io::parse_leading<int>(param(gcode, "TEMP")).value_or(50);
                afc_ace_dryer_.duration_min =
                    text_io::parse_leading<int>(param(gcode, "DURATION")).value_or(90);
                afc_ace_dryer_.remain_min = afc_ace_dryer_.duration_min;
            }
        }
        dispatch_status_update(afc_boxturtle_status_json());
        return 0;
    }
    if (cmd == "LANE_UNLOAD") {
        // Ejects the lane's filament back to the spool: it reads empty after.
        return edit([](AfcLane& l) { l.present = false; });
    }
    return std::nullopt;
}
