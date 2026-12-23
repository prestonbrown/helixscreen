// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_profile.h"

using namespace helix;

#include "../catch_amalgamated.hpp"

// k2-improvements profile
//
// The mod replaces Creality's START_PRINT on stock firmware and narrates each
// step through RESPOND with PREFIX="[START_PRINT]:" plus M117. Every input
// below is the literal text its macros emit (features/macros/*.cfg upstream).
// Its heat soak and M191 chamber wait are the longest stretches of the
// sequence and are the reason SOAKING exists.

TEST_CASE("PrintStartProfile: k2_improvements maps the mod's narration",
          "[profile][print][k2improvements]") {
    auto profile = PrintStartProfile::load("k2_improvements");
    REQUIRE(profile != nullptr);
    REQUIRE_FALSE(profile->is_default());

    struct Row {
        const char* line;
        PrintStartPhase phase; ///< IDLE: not a step
    };
    const auto bed = PrintStartPhase::HEATING_BED;
    const auto chamber = PrintStartPhase::HEATING_CHAMBER;
    const auto none = PrintStartPhase::IDLE;
    const Row rows[] = {
        {"// [START_PRINT]: Waiting for bed to reach 60C...", bed},
        {"// [START_PRINT]: Soaking: 4 min 0 sec left", PrintStartPhase::SOAKING},
        // M191 drives the bed to help the chamber; that is still the chamber's wait.
        {"// [START_PRINT]: Waiting for chamber to reach 45C...", chamber},
        {"// The chamber heater alone can not reach 45.0c, using bed assist ...", chamber},
        {"// [START_PRINT]: Rehoming Z after reaching bedtemp/soak", PrintStartPhase::HOMING},
        {"// [START_PRINT]: Carto meshing bed", PrintStartPhase::BED_MESH},
        {"[GCODE]BOX_NOZZLE_CLEAN", PrintStartPhase::CLEANING},
        {"[GCODE]BOX_GO_TO_EXTRUDE_POS", PrintStartPhase::PURGING},
        // Echoed before anything moves, carrying BED_TEMP and EXTRUDER_TEMP.
        {"// [START_PRINT]: Start print macro called with BED_TEMP=60 EXTRUDER_TEMP=220 "
         "CHAMBER_TEMP=0 MATERIAL=PLA",
         none},
        {"[GCODE]BED_MESH_CALIBRATE_START_PRINT GCODE_FILE='bench.gcode' BED_TEMP=60 "
         "EXTRUDER_TEMP=220",
         none},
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
