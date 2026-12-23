// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_profile.h"

using namespace helix;

#include "../catch_amalgamated.hpp"

// Jacobean's K2 Plus firmware profile
//
// The replacement firmware's START_PRINT (config/k2/start_print.cfg in
// Jacob10383/kalico) narrates each step through STATUS_MSG: M117 plus RESPOND
// PREFIX="[START_PRINT]:". Every input below is that macro's literal text with
// its float temperatures filled in (prestonbrown/helixscreen#2087).

TEST_CASE("PrintStartProfile: k2_jacobean maps the firmware's narration",
          "[profile][print][k2][2087]") {
    auto profile = PrintStartProfile::load("k2_jacobean");
    REQUIRE(profile != nullptr);
    REQUIRE_FALSE(profile->is_default());

    struct Row {
        const char* line;
        PrintStartPhase phase; ///< IDLE: not a step
    };
    const auto bed = PrintStartPhase::HEATING_BED;
    const auto chamber = PrintStartPhase::HEATING_CHAMBER;
    const auto nozzle = PrintStartPhase::HEATING_NOZZLE;
    const auto none = PrintStartPhase::IDLE;
    const Row rows[] = {
        {"[START_PRINT]: Preheating: Nozzle=140C Bed=60.0C Chamber=0.0C", bed},
        {"[START_PRINT]: Waiting for bed to reach 60.0°C...", bed},
        {"[START_PRINT]: Soaking: 4 min 0 sec left", PrintStartPhase::SOAKING},
        {"[START_PRINT]: Using aux fans for bed-assisted chamber heating...", chamber},
        {"[START_PRINT]: Waiting for chamber to reach minimum 40.0°C (target 50.0°C)...", chamber},
        {"[START_PRINT]: Meshing bed", PrintStartPhase::BED_MESH},
        {"[START_PRINT]: Waiting for nozzle to reach 140C before probing...", nozzle},
        {"[START_PRINT]: Setting extruder to 220.0°C...", nozzle},
        // Echoed before anything moves, carrying every temperature name.
        {"[START_PRINT]: Start print macro called with {'EXTRUDER_TEMP': '220', 'BED_TEMP': '60', "
         "'MATERIAL': 'PLA', 'CHAMBER_TEMP': '0', 'MIN_CHAMBER_TEMP': '0'}",
         none},
        {"[START_PRINT]: Setting Z offset of 0.0 for PLA", none},
    };
    for (const auto& row : rows) {
        CAPTURE(row.line);
        PrintStartProfile::MatchResult r;
        REQUIRE(profile->try_match_pattern(row.line, r) == (row.phase != none));
        if (row.phase != none) {
            CHECK(r.phase == row.phase);
        }
    }
}
