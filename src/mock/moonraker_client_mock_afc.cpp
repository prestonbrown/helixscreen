// SPDX-License-Identifier: GPL-3.0-or-later

// AFC rigs under --test: the objects AFC-Klipper-Add-On publishes for each rig's units,
// lanes, hubs, buffers, extruders and switches, and the Python commands that change them, so
// real discovery builds the production AmsBackendAfc. Every field is one AFC 1.2.16's
// get_status() methods publish; the values follow tests/fixtures/afc_*.json, captured from a
// real Box Turtle, a real HTLF toolchanger and a real five-unit rig with an ACE 2.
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
// stealth (an ACE 2 straight to four heads beside four hub units on three more) and afc_direct
// (five hub units and a one-lane Tools unit over four extruders). Each ACE has its own dryer,
// at rest except on afc_ace, and `_MOCK_ACE_ACTION LANE= ACTION=` sets what its unit is doing
// on that lane's slot. `_MOCK_LANE_STAGE LANE=`, `LANE_UNLOAD LANE=` and (ACE lanes)
// `_MOCK_ACE_ROLLBACK LANE=` replay what a lane's drive does on its own over a few seconds.

#include "moonraker_client_mock_afc.h"

#include "core/text_io.h"
#include "helix_thread.h"
#include "mock/moonraker_client_mock_impl.h"
#include "mock_persona.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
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
    /// The hub's name; nullptr takes hub_name_for().
    const char* hub = nullptr;
    double hub_bowden_mm = 1285.0;
    double dist_hub_mm = 194.57;
    /// The unit type's own lane class, published beside the AFC_lane and AFC_stepper aliases.
    const char* lane_class_prefix = nullptr;
    bool hub_switch = false; ///< the hub has a switch; otherwise hub_switch_for() decides
};
constexpr UnitShape kBoxTurtle = {"Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ", true};
constexpr UnitShape kAce = {"Ace_1", "ACE", "AFC_ACE ", "AFC_lane ", false};
constexpr UnitShape kAce2 = {"Ace2_1", "ACE2", "AFC_ACE2 ", "AFC_lane ", false};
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
        {"afc-ace", &kAce},           {"afc_ace2", &kAce2},
        {"afc-ace2", &kAce2},         {"afc_cfs", &kCfs},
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

// Multi-unit rigs. Every field is one AFC publishes; the lanes are unlinked from
// Spoolman, so the weight is the lane's own.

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
    /// The toolhead the rig names outright; nullptr for one toolboard per extruder.
    const helix::mock::AfcToolhead* toolhead = nullptr;
    bool afc_cfg_file = true; ///< AFC.cfg is served at AFC/AFC.cfg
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

// torture: five units over four extruders, after a user rig (tests/fixtures/
// afc_u1_virtual_tools.json): the Box Turtle and the Claymore both feed extruder, the ViViD
// and the EMU both feed extruder3, and the Tools unit's heads sit between them. lane2 and lane9 are
// unmapped, and the tool numbers are neither dense nor in unit order.
constexpr UnitShape kTortureTurtle = {"Turtle_1", "Box_Turtle", "AFC_BoxTurtle ", "AFC_stepper ",
                                      false};
constexpr UnitShape kTortureUnits[] = {kTortureTurtle, kTools, kVivid, kEmu, kClaymore};
constexpr RigLane kTortureLanes[] = {
    {"lane1", 0, "extruder", false, 3, "PLA", "#D2C3C3", 612.0, true},
    {"lane2", 0, "extruder", false, -1, "PLA", "#0004FF", 415.0, false},
    {"lane3", 0, "extruder", false, 4, "PLA", "#9000FF", 780.0, false},
    {"lane4", 0, "extruder", false, 5, "PLA", "#0084FF", 233.0, false},
    {"extruder1", 1, "extruder1", true, 1, "PLA", "#101010", 500.0, true},
    {"extruder2", 1, "extruder2", true, 2, "PLA+", "#2B2B2B", 640.0, true},
    {"lane5", 2, "extruder3", false, 6, "", "", -1.0, false},
    {"lane6", 2, "extruder3", false, 7, "", "", -1.0, false},
    {"lane7", 2, "extruder3", false, 8, "", "", -1.0, false},
    {"lane8", 2, "extruder3", false, 9, "", "", -1.0, false},
    {"lane9", 3, "extruder3", false, -1, "", "", -1.0, false},
    {"lane10", 3, "extruder3", false, 11, "PLA", "#DD00FF", 388.0, true},
    {"lane11", 4, "extruder", false, 12, "", "", -1.0, false},
    {"lane12", 4, "extruder", false, 13, "", "", -1.0, false},
    {"lane13", 4, "extruder", false, 14, "", "", -1.0, false},
    {"lane14", 4, "extruder", false, 15, "", "", -1.0, false},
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

// canvas: an Elegoo Centauri Carbon 2 Combo on COSMOS, as its canvas.cfg configures it
// (meta-opencentauri/recipes-data/klipper-afc-addon/files/centauri-carbon-2/canvas.cfg): one
// [AFC_canvas CANVAS_1] whose four [AFC_canvas_lane CANVAS_n] lanes (T0-T3, dist_hub 1200) run to
// [AFC_hub toolhead_4way_hub] at the toolhead (afc_bowden_length 8, a switch on hotend:PB1), no
// buffer. AFC_canvas_lane.py registers each lane again as AFC_lane and AFC_stepper. COSMOS keeps
// AFC's config read-only beside Klipper's, so there is no AFC/AFC.cfg.
constexpr UnitShape kCanvas = {
    "CANVAS_1",          "canvas", "AFC_canvas ", "AFC_lane ",        false, -1.0, 0.0, nullptr,
    "toolhead_4way_hub", 8.0,      1200.0,        "AFC_canvas_lane ", true};
constexpr UnitShape kCanvasUnits[] = {kCanvas};
constexpr RigLane kCanvasLanes[] = {
    {"CANVAS_1", 0, "extruder", false, 0, "PLA", "#1A1A1A", 1000.0, true},
    {"CANVAS_2", 0, "extruder", false, 1, "PLA", "#E53935", 1000.0, false},
    {"CANVAS_3", 0, "extruder", false, 2, "PETG", "#FFFFFF", 820.0, false},
    {"CANVAS_4", 0, "extruder", false, 3, "PLA", "#1E88E5", 450.0, false},
};
// [AFC_extruder extruder] and [AFC] tool_cut from COSMOS's canvas.cfg and afc.cfg.
const helix::mock::AfcToolhead kCanvasToolhead = {"!hotend:PB1", "", 43.5, 32.0, 8.0, 15.0, true};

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
    {"canvas", kCanvasUnits, std::size(kCanvasUnits), kCanvasLanes, std::size(kCanvasLanes),
     "CANVAS_1", &kCanvasToolhead, false},
    {"afc_canvas", kCanvasUnits, std::size(kCanvasUnits), kCanvasLanes, std::size(kCanvasLanes),
     "CANVAS_1", &kCanvasToolhead, false},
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

/// The units @p mode runs: a rig's, or the one-unit rig's (the Box Turtle when no AFC mode
/// is selected).
std::vector<UnitShape> rig_units_for(std::string_view mode) {
    if (const Rig* rig = rig_for(mode)) {
        return {rig->units, rig->units + rig->unit_count};
    }
    const UnitShape* shape = unit_shape_for(mode);
    return {shape ? *shape : kBoxTurtle};
}

/// The hub a unit's lanes run through, as AFC's templates name it: an ACE's is
/// `<unit>_hub`, every other unit's its own name.
std::string hub_name_for(const UnitShape& unit) {
    if (unit.hub) {
        return unit.hub;
    }
    const std::string_view type(unit.type);
    return type == "ACE" || type == "ACE2" ? std::string(unit.name) + "_hub"
                                           : std::string(unit.name);
}

/// Whether the unit's hub has a switch, which AFC_hub.py registers as `<hub>_Hub`. The
/// templates fit one on these units and leave the rest `switch_pin: virtual`; an ACE 2's
/// is fitted as on the live rig the review read.
bool hub_switch_for(const UnitShape& unit) {
    if (unit.hub_switch) {
        return true;
    }
    static constexpr std::string_view kSwitched[] = {"Box_Turtle", "Night_Owl", "Quattro_Box",
                                                     "Claymore",   "HTLF",      "ACE2"};
    return std::find(std::begin(kSwitched), std::end(kSwitched), std::string_view(unit.type)) !=
           std::end(kSwitched);
}

/// The Klipper extruder an AFC_extruder section drives: `extruder` for `e0`, `extruderN`
/// for `eN`, and an `extruder*` section is its own.
std::string klipper_extruder_for(const std::string& afc_extruder) {
    if (afc_extruder.size() > 1 && afc_extruder[0] == 'e' &&
        afc_extruder.find_first_not_of("0123456789", 1) == std::string::npos) {
        return afc_extruder == "e0" ? std::string("extruder") : "extruder" + afc_extruder.substr(1);
    }
    return afc_extruder;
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

void MoonrakerClientMock::Impl::AfcRig::init_afc_rig(int lanes) {
    const std::string mode = effective_mock_ams_env();
    std::lock_guard<std::mutex> lock(afc_mutex_);
    afc_lanes_.clear();
    afc_loaded_ = -1;
    // The rig is chosen once, here: everything after reads afc_units_, never the mode again.
    afc_units_.clear();
    for (const UnitShape& shape : rig_units_for(mode)) {
        AfcUnit u;
        u.name = shape.name;
        u.type = shape.type;
        u.object_prefix = shape.object_prefix;
        u.lane_prefix = shape.lane_prefix;
        u.hub = hub_name_for(shape);
        u.hub_switch = hub_switch_for(shape);
        u.has_buffer = shape.has_buffer;
        u.fault_distance_mm = shape.fault_distance_mm;
        u.error_sensitivity = shape.error_sensitivity;
        u.buffer_state = shape.buffer_state ? shape.buffer_state : "";
        u.hub_bowden_mm = shape.hub_bowden_mm;
        u.dist_hub_mm = shape.dist_hub_mm;
        u.lane_class_prefix = shape.lane_class_prefix ? shape.lane_class_prefix : "";
        afc_units_.push_back(std::move(u));
    }
    afc_one_unit_ = rig_for(mode) == nullptr;
    afc_toolhead_.reset();
    if (const Rig* rig = rig_for(mode); rig && rig->toolhead) {
        afc_toolhead_ = *rig->toolhead;
    }
    // Each ACE's dryer stands idle; the afc_ace rig's ACE is already part way through a cycle.
    afc_ace_units_.assign(afc_units_.size(), AfcAceUnit{});
    if (afc_one_unit_ && afc_units_.front().type == "ACE") {
        AfcAceUnit& ace = afc_ace_units_.front();
        ace.dryer = "drying";
        ace.target_c = 50;
        ace.duration_min = 240;
        ace.remain_min = 205;
    }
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
    // toolhead's post-gear sensor; a "staging" lane has its spool in but its filament not yet at
    // the load sensor; an "unset" lane has its spool in with nothing known about it; an
    // "m:<material>" lane reads that material.
    int tooled_fault = -1;
    if (const char* fill = std::getenv("HELIX_MOCK_AMS_FILL")) {
        std::string_view rest(fill);
        for (size_t i = 0; !rest.empty() && i < afc_lanes_.size(); ++i) {
            const size_t comma = rest.find(',');
            std::string_view whole = rest.substr(0, comma);
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            AfcLane& l = afc_lanes_[i];
            // "+" joins several settings for one lane ("tools:3@12+m:Silk PLA").
            while (!whole.empty()) {
                const size_t plus = whole.find('+');
                const std::string_view item = whole.substr(0, plus);
                whole =
                    plus == std::string_view::npos ? std::string_view{} : whole.substr(plus + 1);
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
                } else if (item.rfind("m:", 0) == 0) {
                    l.material = std::string(item.substr(2));
                } else if (item.rfind("tools:", 0) == 0) {
                    // AFC multiple tool mapping: "tools:N" gives the lane its own tool plus N-1
                    // more, "tools:N@T" makes T its own. Each lane's extras are numbered apart
                    // from every other lane's.
                    const std::string spec(item.substr(6));
                    const size_t at = spec.find('@');
                    const int count = text_io::parse_leading<int>(spec.substr(0, at)).value_or(1);
                    if (at != std::string::npos) {
                        l.map = text_io::parse_leading<int>(spec.substr(at + 1)).value_or(l.map);
                    }
                    l.extra_tools.clear();
                    for (int k = 1; k < count; ++k) {
                        l.extra_tools.push_back(30 + 10 * static_cast<int>(i) + k);
                    }
                } else if (item == "unset") {
                    l.name.clear();
                    l.material.clear();
                    l.spool_id = 0;
                } else if (item == "prepfault") {
                    l.fault = 1;
                } else if (item == "loadfault") {
                    l.fault = 2;
                } else if (item == "staging") {
                    l.staged = false;
                } else if (item == "toolfault") {
                    l.fault = 3;
                    tooled_fault = static_cast<int>(i);
                }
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
    afc_hub_jam_ = ams_state && std::string_view(ams_state) == "hubjam";
    if (afc_hub_strand_ || afc_head_strand_) {
        afc_loaded_ = -1;
    }
    // A lane with no filament holds no toolhead.
    for (AfcLane& l : afc_lanes_) {
        l.tooled = l.tooled && l.present;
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
    // HELIX_MOCK_AFC_GCODE_AT="<seconds>:<gcode>" runs one AFC command that long after
    // start, as a console line would, so a screen open on the rig can be watched changing.
    if (const char* at = std::getenv("HELIX_MOCK_AFC_GCODE_AT")) {
        const std::string spec(at);
        const size_t colon = spec.find(':');
        const int seconds = colon == std::string::npos
                                ? -1
                                : text_io::parse_leading<int>(spec.substr(0, colon)).value_or(-1);
        if (seconds >= 0) {
            const std::string line = spec.substr(colon + 1);
            helix::make_thread([this, seconds, line] {
                std::this_thread::sleep_for(std::chrono::seconds(seconds));
                gcode_afc_rig(line);
            }).detach();
        }
    }
}

int MoonrakerClientMock::Impl::AfcRig::afc_rig_extruder_count() const {
    if (!owner_.is_mock_afc_rig()) {
        return 1;
    }
    std::lock_guard<std::mutex> lock(afc_mutex_);
    std::vector<std::string> extruders;
    for (const AfcLane& l : afc_lanes_) {
        add_unique(extruders, l.extruder);
    }
    return std::max<int>(1, static_cast<int>(extruders.size()));
}

namespace {
/// The toolhead sensor pin an AFC_extruder of @p index reports: a one-unit rig's is the
/// Box Turtle capture's (tests/fixtures/afc_extruder.json), a multi-unit rig's one per
/// toolboard as on the HTLF capture (tests/fixtures/afc_toolchanger_multiunit.json).
std::string tool_start_pin(bool one_unit, size_t index) {
    return one_unit ? std::string("EBBCan:gpio6") : "nh36_" + std::to_string(index) + ":gpio3";
}

/// The toolhead of extruder @p index: the rig's own, else a one-unit rig's Box Turtle
/// capture (tests/fixtures/afc_extruder.json) or a multi-unit rig's toolboard.
helix::mock::AfcToolhead toolhead_for(const std::optional<helix::mock::AfcToolhead>& rig_head,
                                      bool one_unit, size_t index) {
    if (rig_head) {
        return *rig_head;
    }
    return {tool_start_pin(one_unit, index),
            one_unit ? "EBBCan:gpio24" : "",
            one_unit ? 42.0 : 60.0,
            one_unit ? 90.0 : 65.0,
            25.0,
            25.0,
            false};
}
} // namespace

namespace {
/// [AFC_form_tip] as AFC's shipped AFC.cfg sets it.
constexpr const char* kMockAfcConfig = R"([AFC]
tool_cut: False
form_tip: False
form_tip_cmd: AFC

[AFC_form_tip]
ramming_volume: 0
toolchange_temp: 0
unloading_speed_start: 40
unloading_speed: 15
cooling_tube_position: 35
cooling_tube_length: 10
initial_cooling_speed: 10
final_cooling_speed: 50
cooling_moves: 4
use_skinnydip: False
)";
} // namespace

std::map<std::string, std::string> MoonrakerClientMock::Impl::afc_rig_config_files() {
    const std::string mode = effective_mock_ams_env();
    const Rig* rig = rig_for(mode);
    if ((unit_shape_for(mode) == nullptr && rig == nullptr) || (rig && !rig->afc_cfg_file)) {
        return {};
    }
    std::map<std::string, std::string> files = {{"AFC/AFC.cfg", kMockAfcConfig}};
    // Each unit's [AFC_hub] in the unit's own file, where AFC's installer copies
    // templates/AFC_Turtle_1.cfg; a unit whose lanes all run direct has no hub.
    const std::vector<UnitShape> units = rig_units_for(mode);
    for (size_t u = 0; u < units.size(); ++u) {
        bool hubbed = rig == nullptr;
        for (size_t i = 0; rig && i < rig->lane_count; ++i) {
            hubbed = hubbed || (rig->lanes[i].unit == static_cast<int>(u) && !rig->lanes[i].direct);
        }
        if (!hubbed) {
            continue;
        }
        files[fmt::format("AFC/AFC_{}.cfg", units[u].name)] = fmt::format(
            "[{}{}]\n"
            "hub: {}\n\n"
            "[AFC_hub {}]\n"
            "switch_pin: ^{}:HUB   # Pin for the hub switch\n"
            "afc_bowden_length: {:g}     # Length of the Bowden tube from the hub to the "
            "toolhead sensor in mm.\n"
            "move_dis: 75                # Distance to move the filament within the hub in mm.\n"
            "cut: False                  # Hub cutter installed (e.g. Snappy)\n"
            "assisted_retract: False     # If True, retracts are assisted to prevent loose "
            "windows on the spool\n"
            "cut_cmd: AFC #CMD to use\n"
            "cut_dist: 50                # How much filament to cut off (in mm).\n",
            units[u].object_prefix, units[u].name, hub_name_for(units[u]), hub_name_for(units[u]),
            units[u].name, units[u].hub_bowden_mm);
    }
    return files;
}

nlohmann::json MoonrakerClientMock::Impl::AfcRig::afc_rig_config_sections() const {
    nlohmann::json sections = nlohmann::json::object();
    if (!owner_.is_mock_afc_rig()) {
        return sections;
    }
    // Keyed lowercased as Klipper keys configfile.settings, with the defaults it read.
    const bool tool_cut = afc_toolhead_ && afc_toolhead_->tool_cut;
    sections["afc"] = {{"form_tip", false},
                       {"tool_cut", tool_cut},
                       {"form_tip_cmd", "AFC"},
                       {"long_moves_speed", 150.0},
                       {"rev_long_moves_speed_factor", 1.0}};
    sections["afc_form_tip"] = {{"ramming_volume", 0.0},
                                {"toolchange_temp", 0.0},
                                {"unloading_speed_start", 40.0},
                                {"unloading_speed", 15.0},
                                {"cooling_tube_position", 35.0},
                                {"cooling_tube_length", 10.0},
                                {"initial_cooling_speed", 10.0},
                                {"final_cooling_speed", 50.0},
                                {"cooling_moves", 4},
                                {"use_skinnydip", false},
                                {"skinnydip_distance", 30.0},
                                {"dip_insertion_speed", 30.0},
                                {"dip_extraction_speed", 70.0},
                                {"melt_zone_pause", 0.0},
                                {"cooling_zone_pause", 0.0}};
    std::lock_guard<std::mutex> lock(afc_mutex_);
    std::vector<std::string> extruders;
    std::vector<std::string> tools_unit;
    for (const AfcLane& l : afc_lanes_) {
        add_unique(extruders, l.extruder);
        const AfcUnit& unit = afc_units_[static_cast<size_t>(l.unit)];
        // A toolchanger's lanes live in their AFC_extruder sections.
        if (unit.type != "Toolchanger") {
            sections["afc_stepper " + text_io::to_lower(l.lane)] = {{"unit", unit.name}};
        } else {
            add_unique(tools_unit, l.extruder);
        }
    }
    for (size_t e = 0; e < extruders.size(); ++e) {
        // AFC_extruder.py's options as the templates set them (AFC_Hardware-AFC.cfg), keyed
        // lowercased as Klipper keys configfile.settings. extruder_name defaults to the
        // section name, and Klipper records a default it read; an unset pin_tool_end is
        // read with a None default, which it does not.
        const AfcToolhead head = toolhead_for(afc_toolhead_, afc_one_unit_, e);
        nlohmann::json section = {{"pin_tool_start", head.tool_start},
                                  {"tool_stn", head.tool_stn},
                                  {"tool_stn_unload", head.tool_stn_unload},
                                  {"tool_sensor_after_extruder", 0.0},
                                  {"tool_unload_speed", head.tool_unload_speed},
                                  {"tool_load_speed", head.tool_load_speed},
                                  {"extruder_name", klipper_extruder_for(extruders[e])}};
        if (!head.tool_end.empty()) {
            section["pin_tool_end"] = head.tool_end;
        }
        // A toolchanger's heads join its AFC_Toolchanger unit by name.
        const std::string& extruder = extruders[e];
        if (std::find(tools_unit.begin(), tools_unit.end(), extruder) != tools_unit.end()) {
            section["toolchanger_unit"] = "Tools";
            section["unit"] = "Tools";
        }
        sections["afc_extruder " + text_io::to_lower(extruder)] = std::move(section);
    }
    return sections;
}

void MoonrakerClientMock::Impl::AfcRig::append_afc_rig_objects(nlohmann::json& objects) const {
    std::lock_guard<std::mutex> lock(afc_mutex_);
    std::vector<std::string> extruders;
    std::vector<std::string> hubs;
    for (const AfcLane& l : afc_lanes_) {
        add_unique(extruders, l.extruder);
        if (!l.direct) {
            add_unique(hubs, afc_units_[static_cast<size_t>(l.unit)].hub);
        }
    }
    objects.push_back("AFC");
    for (const AfcUnit& unit : afc_units_) {
        objects.push_back(unit.object_prefix + unit.name);
        if (unit.has_buffer) {
            objects.push_back("AFC_buffer " + unit.name);
        }
    }
    for (const std::string& extruder : extruders) {
        objects.push_back("AFC_extruder " + extruder);
        // AFC_extruder.py registers a switch for each toolhead sensor it has a pin for.
        objects.push_back("filament_switch_sensor " + extruder + "_tool_start");
        if (!toolhead_for(afc_toolhead_, afc_one_unit_, 0).tool_end.empty()) {
            objects.push_back("filament_switch_sensor " + extruder + "_tool_end");
        }
    }
    for (const std::string& hub : hubs) {
        objects.push_back("AFC_hub " + hub);
        const auto unit = std::find_if(afc_units_.begin(), afc_units_.end(),
                                       [&hub](const AfcUnit& u) { return u.hub == hub; });
        if (unit != afc_units_.end() && unit->hub_switch) {
            objects.push_back("filament_switch_sensor " + hub + "_Hub");
        }
    }
    // AFC.py makes a virtual bypass switch when no bypass sensor is fitted, and the quiet mode
    // switch while show_quiet_mode is on (its default).
    objects.push_back("filament_switch_sensor virtual_bypass");
    objects.push_back("filament_switch_sensor quiet_mode");
    for (const AfcLane& l : afc_lanes_) {
        const AfcUnit& unit = afc_units_[static_cast<size_t>(l.unit)];
        if (!unit.lane_class_prefix.empty()) {
            objects.push_back(unit.lane_class_prefix + l.lane);
            objects.push_back("AFC_stepper " + l.lane);
        }
        objects.push_back(unit.lane_prefix + l.lane);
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

/// Units whose lanes AFC gives no prep switch, and whose empty lane the mock lets a feed
/// carry to the load sensor (the ACE units judge presence at their slot, not by a feed).
bool no_prep_switch_type(const std::string& type) {
    return type == "HTLF" || type == "Claymore" || type == "OpenAMS";
}

/// How far a strand fed into an empty lane travels before its load sensor reads it.
constexpr double kFeedToLoadSensorMm = 150.0;

/// Whether a unit of @p type is an ACE, which AFC_ACE.py drives.
bool ace_type(const std::string& type) {
    return type == "ACE" || type == "ACE2";
}

/// A filament switch as Klipper's filament_switch_sensor reports it.
nlohmann::json switch_state(bool detected) {
    return {{"filament_detected", detected}, {"enabled", true}};
}
} // namespace

bool MoonrakerClientMock::Impl::AfcRig::set_afc_ace_action_locked(int lane,
                                                                  const std::string& action) {
    if (lane < 0 || lane >= static_cast<int>(afc_lanes_.size())) {
        return false;
    }
    const int unit = afc_lanes_[static_cast<size_t>(lane)].unit;
    const std::string& type = afc_units_[static_cast<size_t>(unit)].type;
    if (type != "ACE" && type != "ACE2") {
        return false;
    }
    // AFC_ACE.py names the slot by its place in the unit: "feeding(slot 2)".
    int slot = 0;
    for (int i = 0; i < lane; ++i) {
        slot += afc_lanes_[static_cast<size_t>(i)].unit == unit ? 1 : 0;
    }
    AfcAceUnit& ace = afc_ace_units_[static_cast<size_t>(unit)];
    ace.status = action.empty() ? "ready" : "busy";
    ace.action = action.empty() ? std::string{} : action + "(slot " + std::to_string(slot) + ")";
    return true;
}

bool MoonrakerClientMock::Impl::AfcRig::set_afc_ace_action(int lane, const std::string& action) {
    {
        std::lock_guard<std::mutex> lock(afc_mutex_);
        if (!set_afc_ace_action_locked(lane, action)) {
            return false;
        }
    }
    owner_.dispatch_status_update(afc_rig_status_json());
    return true;
}

void MoonrakerClientMock::Impl::AfcRig::afc_lane_replay(const std::string& kind, int lane) {
    // One step a second; the busy spell is shorter than a V0 ACE's (14 s staging, 14 s eject)
    // so a recording shows it whole.
    constexpr uint32_t kStepMs = 1000;
    constexpr int kBusySteps = 5;
    const auto publish = [this](auto&& change) {
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            change();
        }
        owner_.dispatch_status_update(afc_rig_status_json());
    };
    const auto lane_at = [this, lane]() -> AfcLane& {
        return afc_lanes_[static_cast<size_t>(lane)];
    };
    std::vector<helix::SharedCallback<void()>> steps;
    helix::SharedCallback<void()> done;
    if (kind == "stage") {
        // As a V0's ACE 2 published it: the lane empty; the spool pushed in trips the prep
        // sensor (an ACE lane already reads Loaded, a lane motor's None) with the ACE at rest;
        // the ACE feeds it; the ACE stops a beat before the load sensor at the hub inlet reads.
        publish([this, lane, lane_at] {
            AfcLane& l = lane_at();
            l.present = false;
            l.staged = false;
            l.tooled = false;
            if (afc_loaded_ == lane)
                afc_loaded_ = -1;
        });
        steps.push_back([publish, lane_at] { publish([lane_at] { lane_at().present = true; }); });
        steps.push_back([publish, this, lane] {
            publish([this, lane] { set_afc_ace_action_locked(lane, "feeding"); });
        });
        for (int i = 1; i < kBusySteps; ++i)
            steps.push_back([] {});
        steps.push_back([publish, this, lane] {
            publish([this, lane] { set_afc_ace_action_locked(lane, ""); });
        });
        done = [publish, lane_at] { publish([lane_at] { lane_at().staged = true; }); };
    } else if (kind == "eject") {
        // As a V0's ACE 2 published it: AFC Ejecting with the lane's sensors as they were; the
        // ACE rewinds; it stops; AFC goes Idle with the lane None and its prep sensor still
        // up; then the prep sensor clears.
        publish([this, lane_at] {
            afc_state_ = "Ejecting";
            lane_at().status_word = "Ejecting";
        });
        steps.push_back([publish, this, lane] {
            publish([this, lane] { set_afc_ace_action_locked(lane, "rollback"); });
        });
        for (int i = 1; i < kBusySteps; ++i)
            steps.push_back([] {});
        steps.push_back([publish, this, lane] {
            publish([this, lane] { set_afc_ace_action_locked(lane, ""); });
        });
        steps.push_back([publish, this, lane_at] {
            publish([this, lane_at] {
                afc_state_ = "Idle";
                lane_at().status_word = "None";
                lane_at().staged = false;
            });
        });
        done = [publish, lane_at] {
            publish([lane_at] {
                AfcLane& l = lane_at();
                l.present = false;
                l.status_word.clear();
            });
        };
    } else {
        // The firmware's periodic rewind of a slot, whatever it holds.
        publish([this, lane] { set_afc_ace_action_locked(lane, "rollback"); });
        for (int i = 1; i < kBusySteps; ++i)
            steps.push_back([] {});
        done = [publish, this, lane] {
            publish([this, lane] { set_afc_ace_action_locked(lane, ""); });
        };
    }
    spdlog::info("[MoonrakerClientMock] AFC lane replay: {} {}", kind,
                 afc_lanes_[static_cast<size_t>(lane)].lane);
    owner_.play_console_steps(std::move(steps), kStepMs, std::move(done));
}

nlohmann::json MoonrakerClientMock::Impl::AfcRig::afc_rig_status_json() const {
    std::vector<AfcUnit> units;
    std::vector<AfcLane> lanes;
    std::vector<AfcAceUnit> aces;
    int loaded = -1;
    bool hub_strand = false;
    bool head_strand = false;
    bool one_unit = true;
    std::optional<AfcToolhead> rig_head;
    std::string state;
    {
        std::lock_guard<std::mutex> lock(afc_mutex_);
        units = afc_units_;
        lanes = afc_lanes_;
        aces = afc_ace_units_;
        loaded = afc_loaded_;
        hub_strand = afc_hub_strand_ || afc_move_at_hub_;
        head_strand = afc_head_strand_;
        one_unit = afc_one_unit_;
        rig_head = afc_toolhead_;
        state = afc_state_;
    }
    if (units.empty()) {
        return nlohmann::json::object();
    }
    const std::string current_extruder =
        loaded >= 0 ? lanes[static_cast<size_t>(loaded)].extruder : std::string("extruder");

    nlohmann::json names = nlohmann::json::array();
    nlohmann::json maps = nlohmann::json::array();
    std::vector<std::string> extruders;
    std::vector<std::string> hubs;
    nlohmann::json buffers = nlohmann::json::array();
    for (const AfcLane& l : lanes) {
        names.push_back(l.lane);
        if (l.map >= 0 && std::find(maps.begin(), maps.end(), tool_name(l.map)) == maps.end()) {
            maps.push_back(tool_name(l.map));
        }
        add_unique(extruders, l.extruder);
        if (!l.direct) {
            add_unique(hubs, units[static_cast<size_t>(l.unit)].hub);
        }
    }
    for (const AfcUnit& unit : units) {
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
    for (const AfcUnit& unit : units) {
        unit_names.push_back(unit.type + " " + unit.name);
    }
    nlohmann::json out;
    // AFC.py get_status, AFC 1.2.16.
    out["AFC"] = {
        {"version", "1.2.16"},
        {"current_load", loaded_lane},
        {"current_lane", nullptr},
        {"next_lane", nullptr},
        {"current_state", state},
        {"current_toolchange", 0},
        {"number_of_toolchanges", 0},
        // A string once Moonraker's Spoolman is set up; the tag pairing mock needs picks to save.
        {"spoolman",
         [] {
             const char* tags = std::getenv("HELIX_MOCK_AFC_TAGS");
             return tags != nullptr && std::string(tags) == "1";
         }()
             ? nlohmann::json("http://localhost:7912")
             : nlohmann::json(nullptr)},
        {"td1_present", false},
        {"lane_data_enabled", false},
        {"error_state", tool_fault},
        {"bypass_state", false},
        {"quiet_mode", false},
        {"position_saved", false},
        {"units", unit_names},
        {"lanes", names},
        {"maps", maps},
        {"extruders", extruders},
        {"hubs", hubs},
        {"buffers", buffers},
        {"message", {{"message", fault_message}, {"type", fault_message.empty() ? "" : "error"}}},
        {"led_state", true},
        {"multiple_tool_mapping", false}};
    out["filament_switch_sensor virtual_bypass"] = switch_state(false);
    out["filament_switch_sensor quiet_mode"] = switch_state(false);

    for (size_t u = 0; u < units.size(); ++u) {
        const AfcUnit& unit = units[u];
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
                unit_hubs.push_back(unit.hub);
            }
        }
        // AFC_unit.py get_status.
        nlohmann::json unit_object = {{"lanes", unit_lanes},
                                      {"extruders", unit_extruders},
                                      {"hubs", unit_hubs},
                                      {"buffers", unit.has_buffer
                                                      ? nlohmann::json::array({unit.name})
                                                      : nlohmann::json::array()}};
        if (unit.type == "ACE" || unit.type == "ACE2") {
            // AFC_ACE.py get_status: the ACE's own state, dryer, climate and slots, as the
            // ACE 2 capture (tests/fixtures/afc_u1_virtual_tools.json) publishes them.
            const AfcAceUnit& ace = aces[u];
            const bool drying = ace.dryer == "drying";
            unit_object["ace_connected"] = true;
            unit_object["ace_status"] = ace.status;
            unit_object["ace_action"] = ace.action;
            unit_object["ace_temp"] = drying ? 47.0 : 27.5;
            unit_object["ace_humidity"] = 21.0;
            unit_object["ace_dryer"] = ace.dryer;
            unit_object["ace_dryer_target"] = ace.target_c;
            unit_object["ace_dryer_duration"] = ace.duration_min;
            // The firmware states the time left in seconds.
            unit_object["ace_dryer_remain"] = ace.remain_min * 60;
            unit_object["ace_dry_rotate"] = false;
            unit_object["ace_status_age"] = 1.48;
            unit_object["ace_status_stale"] = false;
            // The one-unit afc_ace rig's spools carry RFID tags the ACE has read; a rig's ACE
            // holds untagged spools, as the capture's does.
            nlohmann::json slots = nlohmann::json::array();
            int index = 0;
            for (const AfcLane& l : lanes) {
                if (l.unit != static_cast<int>(u)) {
                    continue;
                }
                const bool tagged = one_unit && l.present;
                // The mock's own colors, all "#RRGGBB".
                const auto rgb = static_cast<uint32_t>(
                    tagged && l.color.size() == 7 ? std::strtoul(l.color.c_str() + 1, nullptr, 16)
                                                  : 0);
                slots.push_back({{"index", index++},
                                 {"status", l.present ? "ready" : "empty"},
                                 {"rfid", tagged ? nlohmann::json(2) : nlohmann::json(nullptr)},
                                 {"sku", ""},
                                 {"material", tagged ? l.material : ""},
                                 {"uid", ""},
                                 {"color", {(rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF}},
                                 {"buffer", "rest"}});
            }
            unit_object["ace_slots"] = std::move(slots);
        }
        if (unit.type == "CFS") {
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
        out[unit.object_prefix + unit.name] = std::move(unit_object);

        if (!unit_hubs.empty()) {
            bool at_hub = hub_strand;
            for (const AfcLane& l : lanes) {
                at_hub = at_hub || (l.unit == static_cast<int>(u) && !l.direct && l.tooled);
            }
            // AFC_hub.py get_status, with the Box Turtle capture's cutter settings
            // (tests/fixtures/afc_hub.json).
            out["AFC_hub " + unit.hub] = {{"state", at_hub},
                                          {"cut", false},
                                          {"cut_cmd", "AFC"},
                                          {"cut_dist", 50.0},
                                          {"cut_clear", 120.0},
                                          {"cut_min_length", 300.0},
                                          {"cut_servo_pass_angle", 10.0},
                                          {"cut_servo_clip_angle", 180.0},
                                          {"cut_servo_prep_angle", 80.0},
                                          {"lanes", unit_lanes},
                                          {"afc_bowden_length", unit.hub_bowden_mm}};
            if (unit.hub_switch) {
                out["filament_switch_sensor " + unit.hub + "_Hub"] = switch_state(at_hub);
            }
        }
        if (unit.has_buffer) {
            // AFC_buffer.py get_status.
            const bool detects = unit.fault_distance_mm >= 0.0;
            nlohmann::json active = nullptr;
            for (const AfcLane& l : lanes) {
                if (l.unit == static_cast<int>(u) && l.tooled) {
                    active = l.lane;
                }
            }
            out["AFC_buffer " + unit.name] = {
                {"state", unit.buffer_state.empty() ? std::string(mock_turtleneck_state())
                                                    : unit.buffer_state},
                {"lanes", unit_lanes},
                {"enabled", true},
                {"rotation_distance", nullptr},
                {"active_lane", active},
                {"multiplier_high", 1.15},
                {"multiplier_low", 0.9},
                {"multiplier", 1.0},
                {"fault_detection_enabled", detects},
                {"error_sensitivity", unit.error_sensitivity},
                {"fault_timer", nullptr},
                {"distance_to_fault",
                 detects ? nlohmann::json(unit.fault_distance_mm) : nlohmann::json(nullptr)}};
        }
    }

    for (size_t e = 0; e < extruders.size(); ++e) {
        const std::string& extruder = extruders[e];
        nlohmann::json feeds = nlohmann::json::array();
        nlohmann::json in_tool = nullptr;
        bool tools_unit = false;
        for (const AfcLane& l : lanes) {
            if (l.extruder != extruder) {
                continue;
            }
            feeds.push_back(l.lane);
            tools_unit = units[static_cast<size_t>(l.unit)].type == "Toolchanger";
            if (l.tooled) {
                in_tool = l.lane;
            }
        }
        const bool current = extruder == current_extruder;
        const bool start = !in_tool.is_null() || (current && head_strand);
        const bool end = !in_tool.is_null() && !(current && tool_fault);
        // AFC_extruder.py get_status. on_shuttle: every multi-extruder rig here is a
        // toolchanger, whose carriage holds the current lane's tool; a single toolhead is
        // always on it.
        const AfcToolhead head = toolhead_for(rig_head, one_unit, e);
        const bool has_end = !head.tool_end.empty();
        out["AFC_extruder " + extruder] = {
            {"tool_stn", head.tool_stn},
            {"tool_stn_unload", head.tool_stn_unload},
            {"tool_sensor_after_extruder", 0.0},
            {"tool_unload_speed", head.tool_unload_speed},
            {"tool_load_speed", head.tool_load_speed},
            {"buffer", nullptr},
            {"lane_loaded", in_tool},
            {"tool_start", head.tool_start},
            {"tool_start_status", start},
            {"tool_end", has_end ? nlohmann::json(head.tool_end) : nlohmann::json(nullptr)},
            {"tool_end_status", has_end && end},
            {"lanes", feeds},
            {"on_shuttle", extruders.size() == 1 || current},
            {"is_standalone", tools_unit},
            {"next_pickup", false},
            {"status", "Idle"},
            {"extruder_name", klipper_extruder_for(extruder)}};
        out["filament_switch_sensor " + extruder + "_tool_start"] = switch_state(start);
        if (has_end) {
            out["filament_switch_sensor " + extruder + "_tool_end"] = switch_state(end);
        }
    }

    std::vector<int> unit_lane_number(units.size(), 0);
    for (const AfcLane& l : lanes) {
        const AfcUnit& unit = units[static_cast<size_t>(l.unit)];
        const int number = ++unit_lane_number[static_cast<size_t>(l.unit)];
        const bool load = l.present && l.staged;
        const bool prep = l.present && l.fault != 1;
        // AFC_functions.py get_filament_status, with AFC.py's default LED colors.
        const char* filament_status = !prep      ? "Not Ready"
                                      : !load    ? "Prep"
                                      : l.tooled ? "In Tool"
                                                 : "Ready";
        const char* led = !prep ? "#ff0000" : !load ? "#ffffff" : l.tooled ? "#0000ff" : "#00cc00";
        const std::string tool = l.map >= 0 ? tool_name(l.map) : std::string("NONE");
        // AFC_lane.py get_status, AFC 1.2.16: map is the lane's tool list, current_map the one
        // in use ("" for an unmapped lane). An empty lane reads AFC's cleared values.
        out[unit.lane_prefix + l.lane] = {
            {"name", l.lane},
            {"unit", unit.name},
            {"hub", l.direct ? std::string("direct") : unit.hub},
            {"extruder", l.extruder},
            {"buffer", unit.has_buffer ? nlohmann::json(unit.name) : nlohmann::json(nullptr)},
            {"buffer_status",
             l.tooled && unit.has_buffer ? nlohmann::json("Trailing") : nlohmann::json(nullptr)},
            {"lane", number},
            {"map",
             [&] {
                 nlohmann::json list = nlohmann::json::array({tool});
                 for (const int extra : l.extra_tools) {
                     list.push_back(tool_name(extra));
                 }
                 return list;
             }()},
            {"current_map", l.map >= 0 ? tool : std::string()},
            {"load", load},
            {"prep", prep},
            {"tool_loaded", l.tooled},
            {"loaded_to_hub", load},
            {"material", l.material},
            {"remember_spool", false},
            {"spool_id", l.spool_id > 0 ? nlohmann::json(l.spool_id) : nlohmann::json(nullptr)},
            {"color", l.color},
            {"filament_name", l.name},
            {"spool_vendor", l.vendor},
            {"multi_color_hexes", nlohmann::json::array()},
            {"color_mode", ""},
            {"filament_id", ""},
            {"initial_weight",
             l.present && l.weight < 0.0 ? nlohmann::json(nullptr) : nlohmann::json(1000.0)},
            {"weight", l.weight >= 0.0 ? nlohmann::json(l.weight)
                       : l.present     ? nlohmann::json(nullptr)
                                       : nlohmann::json(0.0)},
            {"extruder_temp", l.extruder_temp > 0 ? nlohmann::json(l.extruder_temp)
                              : l.present         ? nlohmann::json(nullptr)
                                                  : nlohmann::json(0)},
            {"bed_temp", l.bed_temp > 0 ? nlohmann::json(l.bed_temp)
                         : l.present    ? nlohmann::json(nullptr)
                                        : nlohmann::json(0)},
            {"runout_lane", nullptr},
            {"filament_status", filament_status},
            {"filament_status_led", led},
            // An ACE's slot reading "ready" is its load indicator: AFC_ACE.py marks the lane
            // Loaded on it without waiting for the hub inlet, so a lane the ACE is still
            // feeding reads Loaded. Every other unit waits for its load sensor.
            {"status", !l.status_word.empty()                ? l.status_word
                       : l.fault == 1 || l.fault == 2        ? "Error"
                       : l.tooled                            ? "Tooled"
                       : (ace_type(unit.type) ? prep : load) ? "Loaded"
                                                             : "None"},
            {"dist_hub", unit.dist_hub_mm},
            {"td1_td", ""},
            {"td1_color", ""},
            {"td1_scan_time", ""}};
        if (!unit.lane_class_prefix.empty()) {
            // AFC_canvas_lane.py get_status adds the lane's motor and odometer; the aliases are
            // the same object.
            nlohmann::json lane = out[unit.lane_prefix + l.lane];
            lane["canvas_motor"] = "canvas_lane" + std::to_string(number - 1);
            lane["odometer_count"] = 0;
            lane["odometer_distance"] = 0.0;
            out[unit.lane_class_prefix + l.lane] = lane;
            out["AFC_stepper " + l.lane] = lane;
            out[unit.lane_prefix + l.lane] = std::move(lane);
        }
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

void MoonrakerClientMock::Impl::AfcRig::afc_hub_jam_change(int lane) {
    int unloaded = -1;
    {
        std::lock_guard<std::mutex> lock(afc_mutex_);
        unloaded = afc_loaded_;
    }
    afc_move(-1, "Unloading");
    owner_.play_console_steps({}, 1700, [this, lane, unloaded] {
        std::string name;
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            afc_hub_jam_ = false;
            afc_hub_strand_ = true;
            afc_hub_strand_lane_ = unloaded;
            afc_state_ = "Idle";
            name = afc_lanes_[static_cast<size_t>(lane)].lane;
        }
        owner_.dispatch_status_update(afc_rig_status_json());
        owner_.dispatch_gcode_response("!! " + name + " Hub not clear when trying to load.");
    });
}

void MoonrakerClientMock::Impl::AfcRig::afc_move(int lane, const char* state) {
    // AFC reports the operation, then the lane at rest in the toolhead.
    {
        std::lock_guard<std::mutex> lock(afc_mutex_);
        afc_state_ = state;
    }
    owner_.dispatch_status_update({{"AFC", {{"current_state", state}}}});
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
            owner_.dispatch_status_update(afc_rig_status_json());
        });
        for (int i = 0; i < 3; ++i)
            steps.push_back([] {});
    }
    owner_.play_console_steps(std::move(steps), interval, [this, lane] {
        std::string name = "nothing";
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            if (lane >= static_cast<int>(afc_lanes_.size())) {
                return;
            }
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
        owner_.dispatch_status_update(afc_rig_status_json());
    });
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::AfcRig::gcode_afc_rig(const std::string& gcode) {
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
        owner_.dispatch_gcode_response("!! " + message);
        std::lock_guard<std::mutex> lock(owner_.gcode_error_mutex_);
        owner_.last_gcode_error_ = message;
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
        owner_.dispatch_status_update(afc_rig_status_json());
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
        if (afc_hub_jam_ && afc_loaded_ >= 0 && afc_loaded_ != lane) {
            afc_hub_jam_change(lane);
            return 0;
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
        if (afc_hub_strand_) {
            return reject(afc_lanes_[static_cast<size_t>(lane)].lane +
                          " Hub not clear when trying to load.");
        }
        if (afc_hub_jam_ && afc_loaded_ >= 0 && afc_loaded_ != lane) {
            afc_hub_jam_change(lane);
            return 0;
        }
        afc_move(lane, "Loading");
        return 0;
    }
    if (cmd == "LANE_MOVE") {
        // A feed pushes the lane's strand into the hub. A retract pulls a strand out
        // only when it is the moved lane's own: one no lane owns, or another lane's,
        // stays where it is.
        const int lane = lane_param();
        const auto distance = text_io::parse_leading<float>(param(gcode, "DISTANCE"));
        if (lane < 0 || !distance || *distance == 0.0f) {
            return reject("AFC: " + gcode + " needs LANE and a nonzero DISTANCE");
        }
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            AfcLane& moved = afc_lanes_[static_cast<size_t>(lane)];
            if (!moved.present &&
                no_prep_switch_type(afc_units_[static_cast<size_t>(moved.unit)].type)) {
                // A strand inserted by hand in an empty lane with no prep switch: the lane's
                // drive carries it to the load sensor, and back off it on a retract.
                moved.fed_mm = std::max(0.0, moved.fed_mm + *distance);
                moved.present = moved.fed_mm >= kFeedToLoadSensorMm;
                moved.staged = true;
            } else if (*distance > 0.0f) {
                afc_hub_strand_ = true;
                afc_hub_strand_lane_ = lane;
            } else if (lane == afc_hub_strand_lane_) {
                afc_hub_strand_ = false;
                afc_hub_strand_lane_ = -1;
            }
            // cmd_LANE_MOVE reports Moving for the move and Idle after it.
            afc_state_ = "Moving";
        }
        owner_.dispatch_status_update(afc_rig_status_json());
        owner_.play_console_steps({}, 600, [this] {
            {
                std::lock_guard<std::mutex> lock(afc_mutex_);
                afc_state_ = "Idle";
            }
            owner_.dispatch_status_update(afc_rig_status_json());
        });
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
    if (cmd == "AFC_ADD_MAPPING" || cmd == "AFC_REMOVE_MAPPING") {
        const std::string map = param(gcode, "MAP");
        const auto number = map.size() > 1 && (map[0] == 'T' || map[0] == 't')
                                ? text_io::parse_leading<int>(map.substr(1))
                                : std::nullopt;
        if (!number) {
            return reject("AFC: " + gcode + " names no tool");
        }
        const bool add = cmd == "AFC_ADD_MAPPING";
        return edit([&](AfcLane& l) {
            auto& extra = l.extra_tools;
            extra.erase(std::remove(extra.begin(), extra.end(), *number), extra.end());
            if (add && *number != l.map) {
                extra.push_back(*number);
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
        {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            const auto it =
                std::find_if(afc_units_.begin(), afc_units_.end(), [&unit](const AfcUnit& u) {
                    return (u.type == "ACE" || u.type == "ACE2") && unit == u.name;
                });
            if (it == afc_units_.end()) {
                return reject("AFC: " + gcode + " names no ACE unit");
            }
            AfcAceUnit& ace = afc_ace_units_[static_cast<size_t>(it - afc_units_.begin())];
            if (cmd == "AFC_ACE_DRY_STOP") {
                ace.dryer = "stop";
                ace.remain_min = 0;
            } else {
                ace.dryer = "drying";
                ace.target_c = text_io::parse_leading<int>(param(gcode, "TEMP")).value_or(50);
                ace.duration_min =
                    text_io::parse_leading<int>(param(gcode, "DURATION")).value_or(90);
                ace.remain_min = ace.duration_min;
            }
        }
        owner_.dispatch_status_update(afc_rig_status_json());
        return 0;
    }
    // Mock only: what an ACE unit is doing on a lane's slot, published as its ace_action
    // ("feeding", "rollback", ...; no ACTION= puts the unit back at rest).
    if (cmd == "_MOCK_ACE_ACTION") {
        if (!set_afc_ace_action(lane_param(), param(gcode, "ACTION"))) {
            return reject("AFC: " + gcode + " names no ACE lane");
        }
        return 0;
    }
    // Mock only: what a unit's lane drive does with no command sent (afc_lane_replay()).
    if (cmd == "_MOCK_LANE_STAGE" || cmd == "_MOCK_ACE_ROLLBACK") {
        const int lane = lane_param();
        const bool stage = cmd == "_MOCK_LANE_STAGE";
        bool ace = false;
        if (lane >= 0) {
            std::lock_guard<std::mutex> lock(afc_mutex_);
            const std::string& type =
                afc_units_[static_cast<size_t>(afc_lanes_[static_cast<size_t>(lane)].unit)].type;
            ace = type == "ACE" || type == "ACE2";
        }
        if (lane < 0 || (!stage && !ace)) {
            return reject("AFC: " + gcode + (stage ? " names no lane" : " names no ACE lane"));
        }
        afc_lane_replay(stage ? "stage" : "rollback", lane);
        return 0;
    }
    // Tip forming's runtime values and switch: AFC keeps them in memory only.
    if (cmd == "AFC_CHANGE_BLADE") {
        // AFC zeroes the extruder's cuts since the blade was changed in afc_stats.
        std::string extruder = param(gcode, "EXTRUDER");
        if (extruder.empty()) {
            extruder = "extruder";
        }
        json& db = owner_.mock_db();
        if (auto ns = db.find("afc_stats"); ns != db.end() && ns->contains(extruder)) {
            (*ns)[extruder]["cut"]["cut_total_since_changed"] = 0;
        }
        return 0;
    }
    if (cmd == "SET_TIP_FORMING" || cmd == "AFC_TOGGLE_MACRO") {
        spdlog::info("[MoonrakerClientMock] AFC: {}", gcode);
        return 0;
    }
    if (cmd == "LANE_UNLOAD") {
        // The lane's drive winds the filament back off it over seconds; it reads empty after.
        const int lane = lane_param();
        if (lane < 0) {
            return reject("AFC: " + gcode + " names no lane");
        }
        afc_lane_replay("eject", lane);
        return 0;
    }
    return std::nullopt;
}

void MoonrakerClientMock::Impl::init_afc_rig(int lanes) {
    afc_->init_afc_rig(lanes);
}

int MoonrakerClientMock::Impl::afc_rig_extruder_count() const {
    return afc_->afc_rig_extruder_count();
}

nlohmann::json MoonrakerClientMock::Impl::afc_rig_config_sections() const {
    return afc_->afc_rig_config_sections();
}

void MoonrakerClientMock::Impl::append_afc_rig_objects(nlohmann::json& objects) const {
    afc_->append_afc_rig_objects(objects);
}

nlohmann::json MoonrakerClientMock::Impl::afc_rig_status_json() const {
    return afc_->afc_rig_status_json();
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_afc_rig(const std::string& gcode) {
    return afc_->gcode_afc_rig(gcode);
}
