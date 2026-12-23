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
