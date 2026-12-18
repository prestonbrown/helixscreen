// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_profile.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// WonderMaker ZR Ultra-S Profile Tests
//
// Console lines verbatim from Moonraker's gcode_store on a ZR Ultra-S running
// the stock START_PRINT (System 1.1.13), 2026-12-10: first tool T0, adaptive
// 4x4 mesh, then a start on T1.

namespace {

struct Mapped {
    bool matched = false;
    bool tag = false;
    PrintStartPhase phase = PrintStartPhase::IDLE;
    std::string message;
};

Mapped map_line(const PrintStartProfile& profile, const std::string& line) {
    PrintStartProfile::MatchResult result;
    if (profile.try_match_tag(line, result)) {
        return {true, true, result.phase, result.message};
    }
    if (profile.try_match_pattern(line, result)) {
        return {true, false, result.phase, result.message};
    }
    return {};
}

} // namespace

TEST_CASE("PrintStartProfile: wondermaker_zr names the ZR's START_PRINT steps",
          "[profile][print][wondermaker_zr]") {
    auto profile = PrintStartProfile::load("wondermaker_zr");
    REQUIRE(profile != nullptr);
    REQUIRE_FALSE(profile->is_default());
    REQUIRE(profile->name() == "WonderMaker ZR Ultra / ZR Ultra-S");

    struct Case {
        const char* line;
        PrintStartPhase phase;
        const char* message;
    };
    // clang-format off
    const Case cases[] = {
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
    for (const Case& c : cases) {
        CAPTURE(c.line);
        const Mapped m = map_line(*profile, c.line);
        REQUIRE(m.matched);
        // Heat, home, mesh, pick up, heat again: not monotonic in the phase
        // enum, which only a tag may display.
        CHECK(m.tag);
        CHECK(m.phase == c.phase);
        CHECK(m.message == c.message);
    }
}

TEST_CASE("PrintStartProfile: wondermaker_zr leaves the ZR's other lines alone",
          "[profile][print][wondermaker_zr]") {
    auto profile = PrintStartProfile::load("wondermaker_zr");
    REQUIRE(profile != nullptr);
    // Heaters switched off after probing, later probe points, the end marker.
    for (const char* line : {"// WAIT extruder S0", "// Probe current number: 7",
                             "echo: START_PRINT finished", "// WAIT extruder2 S0"}) {
        CAPTURE(line);
        CHECK_FALSE(map_line(*profile, line).tag);
    }
}

TEST_CASE("PrintStartProfile: wondermaker_zr takes the endstop query as the G28",
          "[profile][print][wondermaker_zr]") {
    auto profile = PrintStartProfile::load("wondermaker_zr");
    REQUIRE(profile != nullptr);
    // Every tool change queries the lock endstop too, so it is a response
    // pattern (first detection only), never a tag.
    const Mapped m =
        map_line(*profile, "echelon_stepper trans_stepper:open x:open y:open z:TRIGGERED");
    REQUIRE(m.matched);
    CHECK_FALSE(m.tag);
    CHECK(m.phase == PrintStartPhase::HOMING);
}
