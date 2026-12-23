// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_profile.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// COSMOS (Elegoo Centauri Carbon) Profile Tests
//
// Console lines are verbatim from klippy.log of a CC1 print on COSMOS 26.08
// (2026-09-14): RESPOND and SET_DISPLAY_TEXT output reaches gcode_response
// with the "// " prefix, and SET_DISPLAY_TEXT also sets display_status.message
// without it. The skew line comes from LOAD_SKEW_IF_EXISTS, whose RESPOND
// PREFIX="Info:" goes out raw, so it carries no "// ". Lines for branches that
// print did not take (chamber wait, adaptive mesh, cancels) are the
// SET_DISPLAY_TEXT messages in COSMOS macros.cfg.

TEST_CASE("PrintStartProfile: cosmos_cc1 reads the console narration and the display text",
          "[profile][print][cosmos][phase_object]") {
    auto profile = PrintStartProfile::load("cosmos_cc1");
    REQUIRE(profile != nullptr);
    REQUIRE_FALSE(profile->is_default());
    REQUIRE(profile->name().find("COSMOS") != std::string::npos);
    // SET_DISPLAY_TEXT lands in display_status.message, with no "// " prefix.
    REQUIRE(profile->has_phase_object());
    CHECK(profile->phase_object_name() == "display_status");
    CHECK(profile->phase_object_field() == "message");

    struct Row {
        const char* line;
        PrintStartPhase phase; ///< IDLE: not a step
        int hold_s = 0;
        const char* message = nullptr;
    };
    const auto soak = PrintStartPhase::SOAKING;
    const auto mesh = PrintStartPhase::BED_MESH;
    const auto done = PrintStartPhase::COMPLETE;
    const auto none = PrintStartPhase::IDLE;
    const Row rows[] = {
        // The soak is printed and then waited out in a silent G4.
        {"// Heatsoak: 1.0m", soak, 60, "Heat Soaking..."},
        {"// Heatsoak: 0.5m", soak, 30},
        {"// Heatsoak: 0.0m", soak, 0},
        {"// Heatsoak: 10.0m", soak, 600},
        // M191 waits on the chamber sensor for no known time.
        {"Chamber: 45c", PrintStartPhase::HEATING_CHAMBER, 0, "Heating Chamber..."},
        {"// Using default bed mesh", mesh},
        {"Creating adaptive bed mesh", mesh, 0, "Probing Bed Mesh..."},
        {"// Smart Park location: 41.0714,33.0046.", PrintStartPhase::HEATING_NOZZLE},
        {"// KAMP purge starting at 113.0002, 33.0046 and purging 30.0mm of filament, "
         "requested flow rate is 12.0mm3/s.",
         PrintStartPhase::PURGING},
        // The skew check ends the pre-print whether or not a profile exists.
        {"Info: No skew profile defined. If skew correction is desired, create 'my_skew_profile' "
         "in printer.cfg",
         done},
        {"// Skew profile 'my_skew_profile' found. Loading...", done},
        // Heater wait reports, one a second for minutes.
        {"B:94.5 /105.0 T0:140.1 /140.0", none},
        {"B:105.0 /105.0 T0:212.4 /260.0", none},
        {"// KAMP purge is not using firmware retraction, it is recommended to configure it.",
         none},
        {"// Moving filament tip 5.0mms", none},
        {"NO BED MESH!", none},
        {"NO FILAMENT LOADED!", none},
        {"Calibration process not completed. Please complete initial calibration first", none},
        {"Adaptive bed mesh requires nozzle z homing. Please enable nozzle z homing.", none},
    };
    PrintStartProfile::MatchResult r;
    for (const auto& row : rows) {
        CAPTURE(row.line);
        REQUIRE(profile->try_match_pattern(row.line, r) == (row.phase != none));
        if (row.phase != none) {
            CHECK(r.phase == row.phase);
            CHECK(r.hold_seconds == row.hold_s);
            if (row.message) {
                CHECK(r.message == row.message);
            }
        }
    }

    // The display copy of the soak announces the same hold as the console line.
    REQUIRE(profile->try_match_state("Heatsoak: 10.0m", r));
    CHECK(r.phase == soak);
    CHECK(r.hold_seconds == 600);
    REQUIRE(profile->try_match_state("Using default bed mesh", r));
    CHECK(r.phase == mesh);
}
