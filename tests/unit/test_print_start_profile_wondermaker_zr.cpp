// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_profile.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// WonderMaker ZR Ultra-S Profile Tests
//
// Console lines verbatim from Moonraker's gcode_store on a ZR Ultra-S running
// the stock START_PRINT (System 1.1.13), 2026-12-10: first tool T0, adaptive
// 4x4 mesh, then a start on T1.

TEST_CASE("PrintStartProfile: wondermaker_zr names the ZR's START_PRINT steps",
          "[profile][print][wondermaker_zr]") {
    auto profile = PrintStartProfile::load("wondermaker_zr");
    REQUIRE(profile != nullptr);
    REQUIRE_FALSE(profile->is_default());
    REQUIRE(profile->name() == "WonderMaker ZR Ultra / ZR Ultra-S");

    struct Row {
        const char* line;
        PrintStartPhase phase;
        const char* message;
    };
    // Heat, home, mesh, pick up, heat again: not monotonic in the phase enum, which only a
    // tag may display.
    // clang-format off
    const Row tags[] = {
        {"echo: START_PRINT begin",         PrintStartPhase::INITIALIZING,   "Preparing..."},
        {"// WAIT extruder S140",           PrintStartPhase::HEATING_NOZZLE, "Heating T0 for probing..."},
        {"echo: Nozzle is cleaning",        PrintStartPhase::CLEANING,       "Cleaning nozzle..."},
        {"echo: Z-axis is homing",          PrintStartPhase::HOMING,         "Homing Z..."},
        {"// Generating new points...",     PrintStartPhase::BED_MESH,       "Probing bed mesh..."},
        {"// Probe current number: 0",      PrintStartPhase::BED_MESH,       "Probing bed mesh..."},
        {"echo: start change tool T1",      PrintStartPhase::INITIALIZING,   "Picking up T1..."},
        {"// WAIT extruder1 S220",          PrintStartPhase::HEATING_NOZZLE, "Heating nozzle to 220 \xC2\xB0" "C..."},
        {"// WAIT extruder S215",           PrintStartPhase::HEATING_NOZZLE, "Heating nozzle to 215 \xC2\xB0" "C..."},
    };
    // clang-format on
    PrintStartProfile::MatchResult r;
    for (const Row& row : tags) {
        CAPTURE(row.line);
        REQUIRE(profile->try_match_tag(row.line, r));
        CHECK(r.phase == row.phase);
        CHECK(r.message == row.message);
    }
    // Heaters switched off after probing, later probe points, the end marker.
    for (const char* line : {"// WAIT extruder S0", "// Probe current number: 7",
                             "echo: START_PRINT finished", "// WAIT extruder2 S0"}) {
        CAPTURE(line);
        CHECK_FALSE(profile->try_match_tag(line, r));
    }
    // Every tool change queries the lock endstop too, so the G28's query is a response
    // pattern (first detection only), never a tag.
    const char* endstop = "echelon_stepper trans_stepper:open x:open y:open z:TRIGGERED";
    CHECK_FALSE(profile->try_match_tag(endstop, r));
    REQUIRE(profile->try_match_pattern(endstop, r));
    CHECK(r.phase == PrintStartPhase::HOMING);
}
