// SPDX-License-Identifier: GPL-3.0-or-later

// AFC rigs under --test: the objects AFC-Klipper-Add-On publishes for each rig's units,
// lanes, hubs, buffers and extruders, and the Python commands that change them, so real
// discovery builds the production AmsBackendAfc. The shapes follow tests/fixtures/afc_*.json,
// captured from a real Box Turtle and a real HTLF toolchanger.
//
// One-unit rigs: HELIX_MOCK_AMS=afc runs `[AFC_BoxTurtle Turtle_1]` with four
// `[AFC_stepper laneN]`, one hub, one TurtleNeck buffer and one extruder. afc_ace swaps the
// Box Turtle for an ACE Pro run through AFC DEV (`[AFC_ACE Ace_1]` over `[AFC_lane laneN]`, no
// buffer), whose unit object carries AFC_ACE.py's dryer and climate fields and which answers
// AFC_ACE_DRY / AFC_ACE_DRY_STOP. quattro_box and afc_bmcu run a Quattro Box or a BMCU the same
// way, as `[AFC_QuattroBox QuattroBox_1]` / `[AFC_BMCU BMCU_1]` over `[AFC_lane laneN]`, with
// the TurtleNeck buffer.
//
// Multi-unit rigs, each a fixed layout: multi (a Box Turtle and a Night Owl on one extruder),
// mixed (a Box Turtle with a direct lane per extruder beside two OpenAMS hubs), vivid (two Box
// Turtles and a ViViD on one extruder), htlf (an HTLF with direct and hub lanes beside a
// toolchanger's Tools unit), torture (five units over four extruders, two lanes unmapped),
// stealth (an ACE straight to four heads beside four hub units on three more) and afc_direct
// (five hub units and a one-lane Tools unit over four extruders).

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

/// The Klipper names of one AFC unit.
struct UnitShape {
    const char* name;          ///< the unit's instance name, which its hub and buffer share
    const char* type;          ///< AFC.units' type token
    const char* object_prefix; ///< the unit object's Klipper prefix
    const char* lane_prefix;   ///< the lanes' Klipper prefix
    bool has_buffer;           ///< a buffer sits between hub and toolhead
    /// The buffer's fault detection: on at this distance to a fault, off when negative.
    double fault_distance_mm = -1.0;
    double error_sensitivity = 0.0;
    /// The buffer's state; nullptr takes HELIX_MOCK_BUFFER_STATE.
    const char* buffer_state = nullptr;
};
constexpr UnitShape kBoxTurtle = {"Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ", true};
constexpr UnitShape kAce = {"Ace_1", "ACE", "AFC_ACE ", "AFC_lane ", false};
constexpr UnitShape kCfs = {"cfs_1", "CFS", "AFC_CFS ", "AFC_lane ", false};
// A TurtleNeck buffer belongs to the toolhead path, not the unit: these rigs carry one.
constexpr UnitShape kQuattroBox = {"QuattroBox_1", "Quattro_Box", "AFC_QuattroBox ", "AFC_lane ",
                                   true};
constexpr UnitShape kBmcu = {"BMCU_1", "BMCU", "AFC_BMCU ", "AFC_lane ", true};

/// The one-unit rig an AFC mock mode runs, nullptr for a mode that is not one.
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

/// A lane's filament as a one-unit rig loads it. Spools 1-3 mirror the mock Spoolman's;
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

// ---------------------------------------------------------------------------
// Multi-unit rigs. Every field is one AFC publishes; the lanes are unlinked from
// Spoolman, so the weight is the lane's own.
// ---------------------------------------------------------------------------

/// One lane of a fixed rig. An empty material is an empty lane.
struct RigLane {
    const char* lane;
    int unit;             ///< index into the rig's units
    const char* extruder; ///< the AFC_extruder it feeds
    bool direct;          ///< straight to the extruder, no hub
    int map;              ///< T number, -1 = unmapped
    const char* material;
    const char* color;
    double weight;
    bool tooled; ///< in its extruder's toolhead
};

struct Rig {
    std::string_view mode;
    const UnitShape* units;
    size_t unit_count;
    const RigLane* lanes;
    size_t lane_count;
    const char* current_lane; ///< AFC.current_load
};

constexpr UnitShape kNightOwl = {"Night_Owl_1", "Night_Owl", "AFC_NightOwl ", "AFC_stepper ",
                                 false};
constexpr UnitShape kTurtleNoBuffer = {"Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ",
                                       false};
constexpr UnitShape kTurtle2 = {"Turtle_2", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ", false};
constexpr UnitShape kVivid = {"Vivid_1", "ViViD", "AFC_vivid ", "AFC_lane ", false};
constexpr UnitShape kOpenAms1 = {"AMS_1", "OpenAMS", "AFC_OpenAMS ", "AFC_lane ", false};
constexpr UnitShape kOpenAms2 = {"AMS_2", "OpenAMS", "AFC_OpenAMS ", "AFC_lane ", false};
// AFC drives Bambu AMS hardware through OpenAMS, whatever the instance is called.
constexpr UnitShape kOpenAmsBambu1 = {"Bambu_1", "OpenAMS", "AFC_OpenAMS ", "AFC_lane ", false};
constexpr UnitShape kOpenAmsBambu2 = {"Bambu_2", "OpenAMS", "AFC_OpenAMS ", "AFC_lane ", false};
constexpr UnitShape kAce2 = {"Ace2_1", "ACE", "AFC_ACE ", "AFC_lane ", false};
constexpr UnitShape kTools = {"Tools", "Toolchanger", "AFC_Toolchanger ", "AFC_lane ", false};
constexpr UnitShape kEmu = {"EMU_1", "EMU", "AFC_EMU ", "AFC_lane ", false};
constexpr UnitShape kClaymore = {"HTLF_claymore_1", "Claymore", "AFC_Claymore ", "AFC_lane ",
                                 false};

// multi: a Box Turtle and a Night Owl, both through their hubs to one extruder.
constexpr UnitShape kMultiUnits[] = {kTurtleNoBuffer, kNightOwl};
constexpr RigLane kMultiLanes[] = {
    {"lane1", 0, "extruder", false, 0, "ASA", "#000000", 1000.0, true},
    {"lane2", 0, "extruder", false, 1, "PLA", "#FF0000", 750.0, false},
    {"lane3", 0, "extruder", false, 2, "PLA", "#00FF00", 500.0, false},
    {"lane4", 0, "extruder", false, 3, "", "", -1.0, false},
    {"lane5", 1, "extruder", false, 4, "PETG", "#1E88E5", 1000.0, false},
    {"lane6", 1, "extruder", false, 5, "PLA", "#FDD835", 800.0, false},
};

// mixed: a Box Turtle with a direct lane per extruder, beside two OpenAMS units each
// through its own hub to an extruder of its own. The Box Turtle's buffer watches for faults.
constexpr UnitShape kMixedTurtle = {
    "Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ", true, 25.0, 7.0, "Trailing"};
constexpr UnitShape kMixedUnits[] = {kMixedTurtle, kOpenAms1, kOpenAms2};
constexpr RigLane kMixedLanes[] = {
    {"lane1", 0, "extruder", true, 0, "ASA", "#000000", 1000.0, true},
    {"lane2", 0, "extruder1", true, 1, "PLA", "#FF0000", 800.0, false},
    {"lane3", 0, "extruder2", true, 2, "PETG", "#00FF00", 600.0, false},
    {"lane4", 0, "extruder3", true, 3, "PLA", "#FFFFFF", 400.0, false},
    {"lane5", 1, "extruder4", false, 4, "PETG", "#1E88E5", 1000.0, false},
    {"lane6", 1, "extruder4", false, 5, "PLA", "#FDD835", 850.0, false},
    {"lane7", 1, "extruder4", false, 6, "ABS", "#8E24AA", 700.0, false},
    {"lane8", 1, "extruder4", false, 7, "TPU", "#FF6F00", 550.0, false},
    {"lane9", 2, "extruder5", false, 8, "PLA", "#E53935", 1000.0, false},
    {"lane10", 2, "extruder5", false, 9, "ASA", "#43A047", 900.0, false},
    {"lane11", 2, "extruder5", false, 10, "PETG", "#90CAF9", 800.0, false},
    {"lane12", 2, "extruder5", false, 11, "PLA-CF", "#424242", 700.0, false},
};

// vivid: two Box Turtles and a ViViD, each through its own hub to one extruder.
constexpr UnitShape kVividUnits[] = {kTurtleNoBuffer, kTurtle2, kVivid};
constexpr RigLane kVividLanes[] = {
    {"lane1", 0, "extruder", false, 0, "ASA", "#000000", 1000.0, true},
    {"lane2", 0, "extruder", false, 1, "PLA", "#FF0000", 800.0, false},
    {"lane3", 0, "extruder", false, 2, "PETG", "#00FF00", 600.0, false},
    {"lane4", 0, "extruder", false, 3, "PLA", "#FFFFFF", 400.0, false},
    {"lane5", 1, "extruder", false, 4, "ABS", "#0000FF", 900.0, false},
    {"lane6", 1, "extruder", false, 5, "PLA", "#FDD835", 750.0, false},
    {"lane7", 1, "extruder", false, 6, "PETG", "#8E24AA", 500.0, false},
    {"lane8", 1, "extruder", false, 7, "ASA", "#FF6F00", 650.0, false},
    {"lane13", 2, "extruder", false, 8, "PLA", "#E53935", 1000.0, false},
    {"lane14", 2, "extruder", false, 9, "PLA-CF", "#424242", 900.0, false},
    {"lane15", 2, "extruder", false, 10, "PETG", "#90CAF9", 800.0, false},
    {"lane16", 2, "extruder", false, 11, "TPU", "#00E676", 700.0, false},
};

// htlf: the HTLF of tests/fixtures/afc_toolchanger_multiunit.json, two lanes straight to
// their own extruders and two through its hub to a third, beside a toolchanger's Tools unit
// whose lanes are its heads.
constexpr UnitShape kHtlf = {"HTLF_1", "HTLF", "AFC_HTLF ", "AFC_lane ",
                             true,     -1.0,   0.0,         "Advancing"};
constexpr UnitShape kHtlfUnits[] = {kHtlf, kTools};
constexpr RigLane kHtlfLanes[] = {
    {"lane1", 0, "extruder", true, 0, "ABS", "#FCFBFB", 493.0, true},
    {"lane2", 0, "extruder1", true, 2, "ABS", "#0D2441", 430.0, true},
    {"lane3", 0, "extruder2", false, 1, "ASA", "#0F274E", 581.0, false},
    {"lane4", 0, "extruder2", false, 3, "", "", -1.0, false},
    {"extruder3", 1, "extruder3", true, 4, "PLA", "#FFFFFF", 30.0, true},
    {"extruder4", 1, "extruder4", true, 5, "", "", -1.0, false},
    {"extruder5", 1, "extruder5", true, 6, "", "", -1.0, false},
};

// torture: five units over four extruders, after a user rig: the Box Turtle and the
// Claymore both feed e0, the ViViD and the EMU both feed e3, and the Tools unit's heads
// sit between them. lane2 and lane9 are unmapped, and the tool numbers are neither dense
// nor in unit order.
constexpr UnitShape kTortureTurtle = {"Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ",
                                      false};
constexpr UnitShape kTortureUnits[] = {kTortureTurtle, kTools, kVivid, kEmu, kClaymore};
constexpr RigLane kTortureLanes[] = {
    {"lane1", 0, "e0", false, 3, "PLA", "#D2C3C3", 612.0, true},
    {"lane2", 0, "e0", false, -1, "PLA", "#0004FF", 415.0, false},
    {"lane3", 0, "e0", false, 4, "PLA", "#9000FF", 780.0, false},
    {"lane4", 0, "e0", false, 5, "PLA", "#0084FF", 233.0, false},
    {"e1", 1, "e1", true, 1, "PLA", "#101010", 500.0, true},
    {"e2", 1, "e2", true, 2, "PLA+", "#2B2B2B", 640.0, true},
    {"lane5", 2, "e3", false, 6, "", "", -1.0, false},
    {"lane6", 2, "e3", false, 7, "", "", -1.0, false},
    {"lane7", 2, "e3", false, 8, "", "", -1.0, false},
    {"lane8", 2, "e3", false, 9, "", "", -1.0, false},
    {"lane9", 3, "e3", false, -1, "", "", -1.0, false},
    {"lane10", 3, "e3", false, 11, "PLA", "#DD00FF", 388.0, true},
    {"lane11", 4, "e0", false, 12, "", "", -1.0, false},
    {"lane12", 4, "e0", false, 13, "", "", -1.0, false},
    {"lane13", 4, "e0", false, 14, "", "", -1.0, false},
    {"lane14", 4, "e0", false, 15, "", "", -1.0, false},
};

// stealth: a StealthChanger-style toolchanger. An ACE runs each lane straight to its own
// head (T0-T3) and four hub units feed three more, the last two sharing extruder6.
constexpr UnitShape kStealthTurtle = {"Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ",
                                      false};
constexpr UnitShape kStealthUnits[] = {kAce2, kOpenAms1, kStealthTurtle, kOpenAmsBambu1,
                                       kOpenAmsBambu2};
constexpr RigLane kStealthLanes[] = {
    {"lane1", 0, "extruder", true, 0, "PLA", "#E53935", 700.0, true},
    {"lane2", 0, "extruder1", true, 1, "PLA", "#9E9E9E", 610.0, false},
    {"lane3", 0, "extruder2", true, 2, "PETG", "#F8BBD0", 540.0, false},
    {"lane4", 0, "extruder3", true, 3, "PLA", "#212121", 480.0, false},
    {"lane5", 1, "extruder4", false, 4, "PLA", "#1E88E5", 390.0, false},
    {"lane6", 1, "extruder4", false, 5, "", "", -1.0, false},
    {"lane7", 1, "extruder4", false, 6, "", "", -1.0, false},
    {"lane8", 1, "extruder4", false, 7, "", "", -1.0, false},
    {"lane9", 2, "extruder5", false, 8, "PLA", "#F8BBD0", 650.0, false},
    {"lane10", 2, "extruder5", false, 9, "PLA", "#EF9A9A", 520.0, false},
    {"lane11", 2, "extruder5", false, 10, "", "", -1.0, false},
    {"lane12", 2, "extruder5", false, 11, "", "", -1.0, false},
    {"lane13", 3, "extruder6", false, 12, "PLA", "#43A047", 300.0, false},
    {"lane14", 3, "extruder6", false, 13, "", "", -1.0, false},
    {"lane15", 3, "extruder6", false, 14, "", "", -1.0, false},
    {"lane16", 3, "extruder6", false, 15, "", "", -1.0, false},
    {"lane17", 4, "extruder6", false, 16, "PLA", "#FDD835", 280.0, false},
    {"lane18", 4, "extruder6", false, 17, "", "", -1.0, false},
    {"lane19", 4, "extruder6", false, 18, "", "", -1.0, false},
    {"lane20", 4, "extruder6", false, 19, "", "", -1.0, false},
};

// afc_direct: five hub units and a toolchanger's one-lane Tools unit, whose lane runs
// straight to its own head, over four extruders.
constexpr UnitShape kAfcDirectUnits[] = {kTortureTurtle, kTools, kVivid, kEmu, kOpenAms1, kAce2};
constexpr RigLane kAfcDirectLanes[] = {
    {"lane1", 0, "extruder", false, 0, "PLA", "#D2C3C3", 612.0, true},
    {"lane2", 0, "extruder", false, 1, "PLA", "#0004FF", 415.0, false},
    {"lane3", 0, "extruder", false, 2, "PLA", "#9000FF", 780.0, false},
    {"lane4", 0, "extruder", false, 3, "PLA", "#0084FF", 233.0, false},
    {"extruder1", 1, "extruder1", true, 4, "PLA", "#9E9E9E", 500.0, false},
    {"lane6", 2, "extruder2", false, 5, "PLA", "#FFFFFF", 640.0, false},
    {"lane7", 2, "extruder2", false, 6, "", "", -1.0, false},
    {"lane8", 2, "extruder2", false, 7, "", "", -1.0, false},
    {"lane9", 2, "extruder2", false, 8, "", "", -1.0, false},
    {"lane10", 3, "extruder2", false, 9, "", "", -1.0, false},
    {"lane11", 3, "extruder2", false, 10, "PLA", "#F8F8F8", 388.0, false},
    {"lane12", 4, "extruder3", false, 11, "PETG", "#FF7043", 520.0, false},
    {"lane13", 4, "extruder3", false, 12, "", "", -1.0, false},
    {"lane14", 4, "extruder3", false, 13, "", "", -1.0, false},
    {"lane15", 4, "extruder3", false, 14, "", "", -1.0, false},
    {"lane16", 5, "extruder3", false, 15, "PLA", "#EEEEEE", 300.0, false},
    {"lane17", 5, "extruder3", false, 16, "", "", -1.0, false},
    {"lane18", 5, "extruder3", false, 17, "", "", -1.0, false},
    {"lane19", 5, "extruder3", false, 18, "", "", -1.0, false},
};

constexpr Rig kRigs[] = {
    {"multi", kMultiUnits, std::size(kMultiUnits), kMultiLanes, std::size(kMultiLanes), "lane1"},
    {"mixed", kMixedUnits, std::size(kMixedUnits), kMixedLanes, std::size(kMixedLanes), "lane1"},
    {"vivid", kVividUnits, std::size(kVividUnits), kVividLanes, std::size(kVividLanes), "lane1"},
    {"htlf", kHtlfUnits, std::size(kHtlfUnits), kHtlfLanes, std::size(kHtlfLanes), "lane1"},
    {"htlf_tc", kHtlfUnits, std::size(kHtlfUnits), kHtlfLanes, std::size(kHtlfLanes), "lane1"},
    {"htlf_toolchanger", kHtlfUnits, std::size(kHtlfUnits), kHtlfLanes, std::size(kHtlfLanes),
     "lane1"},
    {"torture", kTortureUnits, std::size(kTortureUnits), kTortureLanes, std::size(kTortureLanes),
     "lane1"},
    {"stealth", kStealthUnits, std::size(kStealthUnits), kStealthLanes, std::size(kStealthLanes),
     "lane1"},
    {"afc_direct", kAfcDirectUnits, std::size(kAfcDirectUnits), kAfcDirectLanes,
     std::size(kAfcDirectLanes), "lane1"},
};

/// The multi-unit rig @p mode runs, nullptr for a mode that is not one.
const Rig* rig_for(std::string_view mode) {
    for (const Rig& rig : kRigs) {
        if (rig.mode == mode) {
            return &rig;
        }
    }
    return nullptr;
}

/// The units the selected mode runs: a rig's, or the one-unit rig's (the Box Turtle when no
/// AFC mode is selected).
std::vector<UnitShape> rig_units() {
    const std::string mode = effective_mock_ams_env();
    if (const Rig* rig = rig_for(mode)) {
        return {rig->units, rig->units + rig->unit_count};
    }
    const UnitShape* shape = unit_shape_for(mode);
    return {shape ? *shape : kBoxTurtle};
}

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

/// @p names with @p name appended, unless already there.
void add_unique(std::vector<std::string>& names, const std::string& name) {
    if (std::find(names.begin(), names.end(), name) == names.end()) {
        names.push_back(name);
    }
}

} // namespace

bool MoonrakerClientMock::Impl::is_mock_afc_rig() const {
    if (is_mock_reforge_afc()) {
        return false;
    }
    const std::string mode = effective_mock_ams_env();
    return unit_shape_for(mode) != nullptr || rig_for(mode) != nullptr;
}

void MoonrakerClientMock::Impl::init_afc_rig(int lanes) {
    const std::string mode = effective_mock_ams_env();
    std::lock_guard<std::mutex> lock(afc_mutex_);
    afc_lanes_.clear();
    afc_loaded_ = -1;
    if (const Rig* rig = rig_for(mode)) {
        for (const RigLane* rp = rig->lanes; rp != rig->lanes + rig->lane_count; ++rp) {
            const RigLane& r = *rp;
            AfcLane l;
            l.lane = r.lane;
            l.unit = r.unit;
            l.extruder = r.extruder;
            l.direct = r.direct;
            l.material = r.material;
            l.color = r.color;
            l.weight = r.weight;
            l.map = r.map;
            l.present = r.material[0] != '\0';
            l.tooled = r.tooled;
            if (std::string_view(r.lane) == rig->current_lane) {
                afc_loaded_ = static_cast<int>(afc_lanes_.size());
            }
            afc_lanes_.push_back(std::move(l));
        }
    } else {
        const int real = helix::mock::mock_real_lane_count(mode, lanes);
        if (real != lanes) {
            spdlog::info(
                "[MoonrakerClientMock] AFC mock {} is built with {} lanes; ignoring {} gates", mode,
                real, lanes);
        }
        for (int i = 0; i < std::clamp(real, 1, kMaxLanes); ++i) {
            const LaneSpool& s = kLaneSpools[i];
            AfcLane l;
            l.lane = lane_name(i);
            l.extruder = "extruder";
            l.name = s.name;
            l.material = s.material;
            l.color = s.color;
            l.spool_id = s.spool_id;
            l.weight = s.weight;
            l.map = i;
            l.present = true;
            afc_lanes_.push_back(std::move(l));
        }
        afc_loaded_ = 0;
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
            AfcLane& l = afc_lanes_[i];
            if (item == "empty") {
                l.name.clear();
                l.material.clear();
                l.color.clear();
                l.spool_id = 0;
                l.weight = -1.0;
                l.map = -1;
                l.present = false;
            } else if (item == "ghost") {
                l.present = false;
            } else if (item == "prepfault") {
                l.fault = 1;
            } else if (item == "loadfault") {
                l.fault = 2;
            } else if (item == "toolfault") {
                l.fault = 3;
                tooled_fault = static_cast<int>(i);
            }
        }
    }
    // A lane stopped short of the toolhead is the loaded one; otherwise the rig's, when it
    // has a spool.
    const int rig_loaded = afc_loaded_;
    if (tooled_fault >= 0) {
        afc_loaded_ = tooled_fault;
    } else if (afc_loaded_ >= 0 && !afc_lanes_[static_cast<size_t>(afc_loaded_)].present) {
        afc_loaded_ = -1;
    }
    const char* ams_state = std::getenv("HELIX_MOCK_AMS_STATE");
    afc_hub_strand_ = ams_state && std::string_view(ams_state) == "hubstrand";
    afc_head_strand_ = ams_state && std::string_view(ams_state) == "headstrand";
    if (afc_hub_strand_ || afc_head_strand_) {
        afc_loaded_ = -1;
    }
    // The current lane sits in its extruder's toolhead, alone there.
    if (afc_loaded_ >= 0) {
        const std::string extruder = afc_lanes_[static_cast<size_t>(afc_loaded_)].extruder;
        for (AfcLane& l : afc_lanes_) {
            if (l.extruder == extruder) {
                l.tooled = false;
            }
        }
        afc_lanes_[static_cast<size_t>(afc_loaded_)].tooled = true;
    } else if (rig_loaded >= 0) {
        const std::string extruder = afc_lanes_[static_cast<size_t>(rig_loaded)].extruder;
        for (AfcLane& l : afc_lanes_) {
            if (l.extruder == extruder) {
                l.tooled = false;
            }
        }
    }
}

int MoonrakerClientMock::Impl::afc_rig_extruder_count() const {
    if (!is_mock_afc_rig()) {
        return 1;
    }
    std::lock_guard<std::mutex> lock(afc_mutex_);
    std::vector<std::string> extruders;
    for (const AfcLane& l : afc_lanes_) {
        add_unique(extruders, l.extruder);
    }
    return std::max<int>(1, static_cast<int>(extruders.size()));
}

void MoonrakerClientMock::Impl::append_afc_rig_objects(nlohmann::json& objects) const {
    const std::vector<UnitShape> units = rig_units();
    std::lock_guard<std::mutex> lock(afc_mutex_);
    std::vector<std::string> extruders;
    std::vector<std::string> hubs;
    for (const AfcLane& l : afc_lanes_) {
        add_unique(extruders, l.extruder);
        if (!l.direct) {
            add_unique(hubs, units[static_cast<size_t>(l.unit)].name);
        }
    }
    objects.push_back("AFC");
    for (const UnitShape& unit : units) {
        objects.push_back(std::string(unit.object_prefix) + unit.name);
        if (unit.has_buffer) {
            objects.push_back(std::string("AFC_buffer ") + unit.name);
        }
    }
    for (const std::string& extruder : extruders) {
        objects.push_back("AFC_extruder " + extruder);
    }
    for (const std::string& hub : hubs) {
        objects.push_back("AFC_hub " + hub);
    }
    // The strand at the head is the question the unclaimed-toolhead prompt asks, and it offers
    // the bypass only where AFC drives one: the virtual bypass AFC makes without a switch.
    if (afc_head_strand_) {
        objects.push_back("filament_switch_sensor virtual_bypass");
    }
    for (const AfcLane& l : afc_lanes_) {
        objects.push_back(units[static_cast<size_t>(l.unit)].lane_prefix + l.lane);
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

nlohmann::json MoonrakerClientMock::Impl::afc_rig_status_json() const {
    const std::vector<UnitShape> units = rig_units();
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
    const std::string current_extruder =
        loaded >= 0 ? lanes[static_cast<size_t>(loaded)].extruder : std::string("extruder");

    nlohmann::json names = nlohmann::json::array();
    std::vector<std::string> extruders;
    std::vector<std::string> hubs;
    nlohmann::json buffers = nlohmann::json::array();
    for (const AfcLane& l : lanes) {
        names.push_back(l.lane);
        add_unique(extruders, l.extruder);
        if (!l.direct) {
            add_unique(hubs, units[static_cast<size_t>(l.unit)].name);
        }
    }
    for (const UnitShape& unit : units) {
        if (unit.has_buffer) {
            buffers.push_back(unit.name);
        }
    }
    const nlohmann::json loaded_lane = loaded >= 0
                                           ? nlohmann::json(lanes[static_cast<size_t>(loaded)].lane)
                                           : nlohmann::json(nullptr);
    // A faulted lane's sentence, as AFC words it, one line per lane. A toolhead fault stops
    // the loaded lane short of the post-gear sensor and puts AFC in error.
    std::string fault_message;
    bool tool_fault = false;
    for (const AfcLane& l : lanes) {
        if (l.fault == 3) {
            tool_fault = true;
            fault_message += (fault_message.empty() ? "" : "\n") + l.lane +
                             " filament failed to trigger post extruder gear toolhead sensor, "
                             "CHECK FILAMENT PATH";
            continue;
        }
        if (!l.fault)
            continue;
        // handle_prep_runout's form, which pauses the print.
        if (l.fault == 1) {
            fault_message += std::string(fault_message.empty() ? "" : "\n") +
                             "Runout triggered for lane " + l.lane +
                             " and runout lane is not setup to switch to another lane.\nPlease "
                             "manually load next spool into toolhead and then hit resume to "
                             "continue.";
            continue;
        }
        // handle_lane_failure's form: the lane goes to Error and its name leads the sentence.
        fault_message += (fault_message.empty() ? "" : "\n") + l.lane +
                         " Current lane not loaded, LOAD TRIGGER NOT TRIGGERED";
    }

    nlohmann::json unit_names = nlohmann::json::array();
    for (const UnitShape& unit : units) {
        unit_names.push_back(std::string(unit.type) + " " + unit.name);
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
        {"units", unit_names},
        {"lanes", names},
        {"extruders", extruders},
        {"hubs", hubs},
        {"buffers", buffers},
        {"message", {{"message", fault_message}, {"type", fault_message.empty() ? "" : "error"}}},
        {"led_state", true}};

    for (size_t u = 0; u < units.size(); ++u) {
        const UnitShape& unit = units[u];
        nlohmann::json unit_lanes = nlohmann::json::array();
        std::vector<std::string> unit_extruders;
        nlohmann::json unit_hubs = nlohmann::json::array();
        for (const AfcLane& l : lanes) {
            if (l.unit != static_cast<int>(u)) {
                continue;
            }
            unit_lanes.push_back(l.lane);
            add_unique(unit_extruders, l.extruder);
            if (!l.direct && unit_hubs.empty()) {
                unit_hubs.push_back(unit.name);
            }
        }
        nlohmann::json unit_object = {{"lanes", unit_lanes},
                                      {"extruders", unit_extruders},
                                      {"hubs", unit_hubs},
                                      {"buffers", unit.has_buffer
                                                      ? nlohmann::json::array({unit.name})
                                                      : nlohmann::json::array()}};
        const std::string_view type(unit.type);
        if (type == "ACE") {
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
            int index = 0;
            for (const AfcLane& l : lanes) {
                if (l.unit != static_cast<int>(u)) {
                    continue;
                }
                // The mock's own colors, all "#RRGGBB".
                const auto rgb = static_cast<uint32_t>(
                    l.color.size() == 7 ? std::strtoul(l.color.c_str() + 1, nullptr, 16) : 0);
                slots.push_back({{"index", index++},
                                 {"status", l.present ? "ready" : "empty"},
                                 {"rfid", l.present ? 2 : 0},
                                 {"sku", ""},
                                 {"material", l.present ? l.material : ""},
                                 {"uid", ""},
                                 {"color", {(rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF}}});
            }
            unit_object["ace_slots"] = std::move(slots);
        }
        if (type == "CFS") {
            // AFC_CFS.py get_status: each lane's slot letter and decoded tag.
            nlohmann::json cfs_lanes = nlohmann::json::object();
            char slot = 'A';
            for (const AfcLane& l : lanes) {
                if (l.unit != static_cast<int>(u)) {
                    continue;
                }
                std::string hex = l.color.size() > 1 ? l.color.substr(1) : "";
                nlohmann::json tag = l.present ? nlohmann::json{{"material", l.material},
                                                                {"color", hex},
                                                                {"weight", 1000},
                                                                {"spool_id", nullptr}}
                                               : nlohmann::json(nullptr);
                cfs_lanes[l.lane] = {
                    {"slot", std::string(1, slot++)}, {"present", l.present}, {"tag", tag}};
            }
            unit_object["cfs"] = {{"online", true}, {"lanes", cfs_lanes}};
        }
        out[std::string(unit.object_prefix) + unit.name] = std::move(unit_object);

        if (!unit_hubs.empty()) {
            bool at_hub = hub_strand;
            for (const AfcLane& l : lanes) {
                at_hub = at_hub || (l.unit == static_cast<int>(u) && !l.direct && l.tooled);
            }
            out[std::string("AFC_hub ") + unit.name] = {{"state", at_hub},
                                                        {"afc_bowden_length", 1285.0},
                                                        {"cut", false},
                                                        {"lanes", unit_lanes}};
        }
        if (unit.has_buffer) {
            const bool detects = unit.fault_distance_mm >= 0.0;
            out[std::string("AFC_buffer ") + unit.name] = {
                {"enabled", true},
                {"fault_detection_enabled", detects},
                {"error_sensitivity", unit.error_sensitivity},
                {"distance_to_fault",
                 detects ? nlohmann::json(unit.fault_distance_mm) : nlohmann::json(nullptr)},
                {"lanes", unit_lanes},
                {"state", unit.buffer_state ? unit.buffer_state : mock_turtleneck_state()}};
        }
    }

    for (const std::string& extruder : extruders) {
        nlohmann::json feeds = nlohmann::json::array();
        nlohmann::json in_tool = nullptr;
        for (const AfcLane& l : lanes) {
            if (l.extruder != extruder) {
                continue;
            }
            feeds.push_back(l.lane);
            if (l.tooled) {
                in_tool = l.lane;
            }
        }
        const bool current = extruder == current_extruder;
        const bool head_sees = !in_tool.is_null() || (current && head_strand);
        out["AFC_extruder " + extruder] = {
            {"buffer", nullptr},
            {"lane_loaded", in_tool},
            {"lanes", feeds},
            {"tool_start", "EBBCan:gpio6"},
            {"tool_start_status", head_sees},
            {"tool_end", "EBBCan:gpio24"},
            {"tool_end_status", !in_tool.is_null() && !(current && tool_fault)},
            {"tool_stn", 42.0},
            {"tool_stn_unload", 90.0}};
    }

    std::vector<int> unit_lane_number(units.size(), 0);
    for (const AfcLane& l : lanes) {
        const UnitShape& unit = units[static_cast<size_t>(l.unit)];
        const int number = ++unit_lane_number[static_cast<size_t>(l.unit)];
        out[unit.lane_prefix + l.lane] = {
            {"name", l.lane},
            {"unit", unit.name},
            {"hub", l.direct ? nlohmann::json("direct") : nlohmann::json(unit.name)},
            {"extruder", l.extruder},
            {"buffer", unit.has_buffer ? nlohmann::json(unit.name) : nlohmann::json(nullptr)},
            {"buffer_status",
             l.tooled && unit.has_buffer ? nlohmann::json("Trailing") : nlohmann::json(nullptr)},
            {"lane", number},
            {"map", l.map >= 0 ? nlohmann::json(tool_name(l.map)) : nlohmann::json(nullptr)},
            {"load", l.present},
            {"prep", l.present && l.fault != 1},
            {"tool_loaded", l.tooled},
            {"loaded_to_hub", l.tooled},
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
            {"filament_status", l.tooled ? "In Tool" : (l.present ? "Ready" : "Not Ready")},
            {"status", l.fault == 1 || l.fault == 2 ? "Error"
                       : l.tooled                   ? "Tooled"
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
    if (is_mock_afc_rig()) {
        return afc_rig_status_json();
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
            dispatch_status_update(afc_rig_status_json());
        });
        for (int i = 0; i < 3; ++i)
            steps.push_back([] {});
    }
    play_console_steps(std::move(steps), interval, [this, lane] {
        std::string name = "nothing";
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            // A load takes its extruder's toolhead from whatever lane held it; an unload
            // empties the current lane's.
            const int moved = lane >= 0 ? lane : afc_loaded_;
            if (moved >= 0) {
                const std::string extruder = afc_lanes_[static_cast<size_t>(moved)].extruder;
                for (AfcLane& l : afc_lanes_) {
                    if (l.extruder == extruder) {
                        l.tooled = false;
                    }
                }
            }
            if (lane >= 0) {
                afc_lanes_[static_cast<size_t>(lane)].tooled = true;
                name = afc_lanes_[static_cast<size_t>(lane)].lane;
            }
            afc_loaded_ = lane;
            afc_move_at_hub_ = false;
            afc_state_ = "Idle";
        }
        spdlog::info("[MoonrakerClientMock] AFC: {} in the toolhead", name);
        dispatch_status_update(afc_rig_status_json());
    });
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_afc_rig(const std::string& gcode) {
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t\r\n"));

    // The lane a LANE= parameter names, -1 when it names none.
    const auto lane_param = [&]() -> int {
        const std::string name = param(gcode, "LANE");
        std::lock_guard<std::mutex> lock(afc_mutex_);
        for (size_t i = 0; i < afc_lanes_.size(); ++i) {
            if (name == afc_lanes_[i].lane) {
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
        dispatch_status_update(afc_rig_status_json());
        return 0;
    };

    if (cmd == "TOOL_LOAD" || cmd == "CHANGE_TOOL") {
        const int lane = lane_param();
        if (lane < 0) {
            return reject("AFC: " + gcode + " names no lane");
        }
        if (afc_hub_strand_) {
            return reject(afc_lanes_[static_cast<size_t>(lane)].lane +
                          " Hub not clear when trying to load.");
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
        const std::string unit = param(gcode, "UNIT");
        const std::vector<UnitShape> units = rig_units();
        if (std::none_of(units.begin(), units.end(), [&unit](const UnitShape& u) {
                return std::string_view(u.type) == "ACE" && unit == u.name;
            })) {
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
        dispatch_status_update(afc_rig_status_json());
        return 0;
    }
    if (cmd == "LANE_UNLOAD") {
        // Ejects the lane's filament back to the spool: it reads empty after.
        return edit([](AfcLane& l) { l.present = false; });
    }
    return std::nullopt;
}
