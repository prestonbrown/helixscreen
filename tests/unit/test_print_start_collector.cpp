// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_start_collector.cpp
 * @brief Unit tests for PrintStartCollector pattern matching
 *
 * Tests the regex patterns used to detect PRINT_START phases.
 * Includes test cases from real Voron V2 PRINT_START macro output.
 * These tests don't require LVGL or Moonraker - they test pure regex logic.
 */

#include "../test_helpers/print_start_collector_test_access.h"
#include "moonraker_manager.h"
#include "print_start_profile.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_temperature_state.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PrintStartPhase;

// Line classifiers under test: the collector's universal markers and the
// response patterns of the shipped default profile.

namespace {

/// The phase the default profile reads out of a G-code response, IDLE if none.
PrintStartPhase default_phase(const std::string& line) {
    static const auto profile = PrintStartProfile::load_default();
    PrintStartProfile::MatchResult result;
    return profile->try_match_pattern(line, result) ? result.phase : PrintStartPhase::IDLE;
}

} // namespace

// The default profile's response patterns

TEST_CASE("PrintStart: default profile reads each phase from real and generic lines",
          "[core][print][default_profile]") {
    struct Row {
        const char* line;
        PrintStartPhase expected;
    };
    // Lines from Voron V2 and AD5M Pro START_PRINT macros, their display text,
    // and generic wording; IDLE rows must name no phase.
    const Row rows[] = {
        {"G28", PrintStartPhase::HOMING},
        {"Homing axes", PrintStartPhase::HOMING},
        {"Home All Axes", PrintStartPhase::HOMING},
        {"M190 S60", PrintStartPhase::HEATING_BED},
        {"M140 S60", PrintStartPhase::HEATING_BED},
        {"Heating bed to 60", PrintStartPhase::HEATING_BED},
        {"Heat Bed", PrintStartPhase::HEATING_BED},
        {"BED_TEMP=60", PrintStartPhase::HEATING_BED},
        {"bed heating", PrintStartPhase::HEATING_BED},
        {"M104 S200", PrintStartPhase::HEATING_NOZZLE},
        {"M109 S200", PrintStartPhase::HEATING_NOZZLE},
        {"Heating nozzle to 200", PrintStartPhase::HEATING_NOZZLE},
        {"Heating hotend", PrintStartPhase::HEATING_NOZZLE},
        {"Heating extruder", PrintStartPhase::HEATING_NOZZLE},
        {"EXTRUDER_TEMP=200", PrintStartPhase::HEATING_NOZZLE},
        {"SET_DISPLAY_TEXT MSG=\"Heating extruder and bed for probing\"",
         PrintStartPhase::HEATING_NOZZLE},
        // Klipper does not echo a macro's commands, so a macro-driven QGL is legible
        // only through its display text and QGL's own console report.
        {"QUAD_GANTRY_LEVEL", PrintStartPhase::QGL},
        {"Running QGL", PrintStartPhase::QGL},
        {"Leveling gantry", PrintStartPhase::QGL},
        {"// Gantry-relative probe points:\n// 0: 6.137500 1: 5.125000", PrintStartPhase::QGL},
        {"Z_TILT_ADJUST", PrintStartPhase::Z_TILT},
        {"z tilt adjust", PrintStartPhase::Z_TILT},
        {"Running Z tilt...", PrintStartPhase::Z_TILT},
        // motors-sync announces a sync through respond_info, with or without the "// ".
        {"// Motors synchronization started", PrintStartPhase::MOTOR_SYNC},
        {"Motors synchronization started", PrintStartPhase::MOTOR_SYNC},
        {"BED_MESH_CALIBRATE", PrintStartPhase::BED_MESH},
        {"Loading bed mesh", PrintStartPhase::BED_MESH},
        {"mesh loading", PrintStartPhase::BED_MESH},
        {"Performing bed mesh calibration", PrintStartPhase::BED_MESH},
        {"_KAMP_BED_MESH_CALIBRATE", PrintStartPhase::BED_MESH},
        {"CLEAN_NOZZLE", PrintStartPhase::CLEANING},
        {"NOZZLE_CLEAN", PrintStartPhase::CLEANING},
        {"WIPE_NOZZLE", PrintStartPhase::CLEANING},
        {"nozzle wipe", PrintStartPhase::CLEANING},
        {"SET_DISPLAY_TEXT MSG=\"Cleaning nozzle\"", PrintStartPhase::CLEANING},
        {"PURGE_LINE", PrintStartPhase::PURGING},
        {"VORON_PURGE", PrintStartPhase::PURGING},
        {"LINE_PURGE", PrintStartPhase::PURGING},
        {"Prime Line", PrintStartPhase::PURGING},
        {"PrimeLine", PrintStartPhase::PURGING},
        {"Priming extruder", PrintStartPhase::PURGING},
        {"KAMP_ADAPTIVE_PURGE", PrintStartPhase::PURGING},
        {"Purging", PrintStartPhase::PURGING},
        // QGL and Z_TILT_ADJUST share Klipper's adjust/retry report, so it names neither.
        // SYNC_MOTORS RESTORE_SYNC=1 only reapplies stored offsets: not a sync.
        // Setting a heater to 0 is cooling, and wording that names no phase is noise.
        {"G29", PrintStartPhase::IDLE},
        {"M104", PrintStartPhase::IDLE},
        {"M140 S0", PrintStartPhase::IDLE},
        {"SET_DISPLAY_TEXT MSG=\"Heating for print\"", PrintStartPhase::IDLE},
        {"// Making the following Z adjustments:\n// stepper_z = -1.002280", PrintStartPhase::IDLE},
        {"// Retries: 0/5 Probed points range: 1.742500 tolerance: 0.010000",
         PrintStartPhase::IDLE},
        {"Leveling 3/9", PrintStartPhase::IDLE},
        {"SYNC_MOTORS RESTORE_SYNC=1", PrintStartPhase::IDLE},
        {"// Motors sync position already restored or nothing to restore", PrintStartPhase::IDLE},
        {"// x-Motors adjusted by 3/16 step, magnitude 2045 --> 120", PrintStartPhase::IDLE},
        {"BED_MESH_CLEAR", PrintStartPhase::IDLE},
        {"AFC_Poop: purge_length=100", PrintStartPhase::IDLE},
        {"_PRINT_STATUS S=\"HEATING...\"", PrintStartPhase::IDLE},
        {"_PRINT_STATUS S=\"MESH CHECKING...\"", PrintStartPhase::IDLE},
        {"T:210.5 /210.0 B:60.2 /60.0", PrintStartPhase::IDLE},
        {"SET_LED LED=nozzle RED=1", PrintStartPhase::IDLE},
        {"M141 S45", PrintStartPhase::IDLE},
        {"AFC_PARK", PrintStartPhase::IDLE},
        {"TOOLCHANGE TOOL=0", PrintStartPhase::IDLE},
        {"status_printing", PrintStartPhase::IDLE},
    };
    for (const auto& r : rows) {
        INFO(r.line);
        CHECK(default_phase(r.line) == r.expected);
    }
}

// AREA A: HELIX:PHASE Signal Detection Tests
// Tests for check_helix_phase_signal() method which parses signals like:
// - HELIX:PHASE:STARTING -> sets INITIALIZING phase
// - HELIX:PHASE:COMPLETE -> sets COMPLETE phase
// - Various phase transitions

#include "ui_print_preparation_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/archive_transfers.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/preprint_config_scope.h"
#include "../test_helpers/print_start_collector_fixture.h"
#include "../test_helpers/print_start_collector_test_access.h"
#include "../test_helpers/print_start_profile_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "print_start_analyzer.h"
#include "print_start_collector.h"
#include "print_start_profile.h"
#include "simulated_clock.h"
#include "thermal_rate_model.h"

using namespace helix;
using namespace helix::ui;
// HELIX:PHASE signals

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "PrintStartCollector: a HELIX:PHASE signal is read inside any wrapper",
                 "[print][collector][helix_phase]") {
    struct Row {
        const char* line;
        PrintStartPhase expected;
    };
    const Row rows[] = {
        {"\"HELIX:PHASE:HOMING\"", PrintStartPhase::HOMING},
        {"RESPOND MSG=HELIX:PHASE:HEATING_BED", PrintStartPhase::HEATING_BED},
        {"HELIX:PHASE:QGL   ", PrintStartPhase::QGL},
        {"HELIX:PHASE:CLEANING\n", PrintStartPhase::CLEANING},
        {"M118 HELIX:PHASE:Z_TILT output=prefix", PrintStartPhase::Z_TILT},
        {"HELIX:PHASE:PRIMING", PrintStartPhase::PURGING},
        // An empty or unknown name is not a signal and moves nothing.
        {"HELIX:PHASE:", PrintStartPhase::INITIALIZING},
        {"HELIX:PHASE:UNKNOWN_PHASE", PrintStartPhase::INITIALIZING},
    };
    for (const auto& r : rows) {
        DYNAMIC_SECTION(r.line) {
            start_and_settle();
            send_gcode_response(r.line);
            drain_async_updates();
            CHECK(get_current_phase() == r.expected);
        }
    }
}

// AREA B: Proactive Heater Detection Tests
// Tests for the proactive detection logic in check_fallback_completion() that
// detects "Preparing" phase when:
// - Collector is active but in IDLE phase
// - Heaters are ramping toward target
//
// Note: PrintStartCollectorHeaterFixture is defined above and provides
// helpers for temperature simulation.

// Lifetime: the last reference may drop on a network thread

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "PrintStartCollector: a last reference dropped off the main thread is "
                 "destroyed on the main thread",
                 "[print][collector][lifetime]") {
    auto collector = PrintStartCollector::create(client(), state());
    collector->set_profile(PrintStartProfile::load_default());
    collector->start();
    drain_async_updates();
    const void* addr = collector.get();
    const int armed = helix::test::armed_timer_count(addr);
    REQUIRE(armed >= 1);

    // A network callback's capture is the only reference left when it runs.
    PrintStartCollectorTestAccess::drop_client_references(*collector);
    std::weak_ptr<PrintStartCollector> watch = collector;
    std::thread network([held = std::move(collector)]() mutable { held.reset(); });
    network.join();
    REQUIRE(watch.expired());

    // The ETA timer is untouched off the main thread: it is still armed, and
    // firing it before the destruction runs reaches nothing freed.
    CHECK(helix::test::armed_timer_count(addr) == armed);
    for (lv_timer_t* t : helix::test::armed_timers_for(addr)) {
        lv_timer_ready(t);
    }
    lv_timer_handler();

    drain_async_updates();
    CHECK(helix::test::armed_timer_count(addr) == armed - 1);
}

// Writer Independence (subject ownership)

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "PrintStartCollector: Voron display text names QGL after the first clean",
                 "[print][collector][voron]") {
    start_and_settle();

    // The Voron V2.4 START_PRINT's SET_DISPLAY_TEXT sequence: it cleans the
    // nozzle before and after leveling the gantry.
    const auto display = [&](const char* message) {
        client().dispatch_status_update({{"display_status", {{"message", message}}}});
        drain_async_updates();
        drain_async_updates();
    };

    display("Homing");
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    display("Cleaning nozzle");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
    display("Leveling gantry");
    REQUIRE(get_current_phase() == PrintStartPhase::QGL);
    display("Cleaning nozzle");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
    display("Performing bed mesh calibration");
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    display("Purging");
    REQUIRE(get_current_phase() == PrintStartPhase::PURGING);
}

// Host-Side Pre-Start Echo Suppression

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Pre-start echo: the dispatched block's console echo claims no phase",
                 "[print][collector][1571]") {
    start_and_settle();

    // The K1C bed_mesh pre-start option from printer_database.json, values
    // rendered. Its echo collides with the default profile three times:
    // CX_ROUGH_G28 contains G28 (HOMING), CX_NOZZLE_CLEAR (CLEANING), and
    // BED_MESH_CALIBRATE (BED_MESH) — none of which the printer has run.
    const std::string block = "CX_ROUGH_G28 EXTRUDER_TEMP=240 BED_TEMP=60\n"
                              "CX_NOZZLE_CLEAR\n"
                              "ACCURATE_G28\n"
                              "BED_MESH_CALIBRATE\n"
                              "PRINT_PREPARED";
    collector().note_host_side_pre_start(block);

    SECTION("verbatim whole-block echo") {
        send_gcode_response(block);
        drain_async_updates();
        CHECK(get_current_phase() == PrintStartPhase::INITIALIZING);
    }

    SECTION("per-line echo of a multi-line block") {
        send_gcode_response("CX_ROUGH_G28 EXTRUDER_TEMP=240 BED_TEMP=60");
        drain_async_updates();
        CHECK(get_current_phase() == PrintStartPhase::INITIALIZING);
        send_gcode_response("CX_NOZZLE_CLEAR");
        drain_async_updates();
        CHECK(get_current_phase() == PrintStartPhase::INITIALIZING);
        send_gcode_response("BED_MESH_CALIBRATE");
        drain_async_updates();
        CHECK(get_current_phase() == PrintStartPhase::INITIALIZING);
    }

    // Positive control: the printer's own narration in the same window still
    // claims its phase through the same collector, so the checks above cannot
    // pass merely because nothing matched at all.
    send_gcode_response("M190 S60");
    drain_async_updates();
    CHECK(get_current_phase() == PrintStartPhase::HEATING_BED);
}

// Heating-phase heater correction (signal-latched, temp-aware relabel)
//
// These drive the phase via the REAL gcode signal path (send_gcode_response),
// so real_signal_seen_ is genuinely set and the proactive detector is gated
// off — exactly the K2 condition where a latched M109 leaves the label stuck
// on the wrong heater. check_fallback_completion() must then re-derive the
// shown heater from live temps, bed-first, without ever relabeling a
// firmware's ordered non-heating phase.

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Heater correction: a latched heating phase follows the heater still heating",
                 "[print][collector][heating][heater_correction]") {
    struct Row {
        const char* what;
        const char* line;        ///< latches the phase through the real signal path
        PrintStartPhase latched; ///< precondition
        int bed, bed_target, nozzle, nozzle_target;
        PrintStartPhase expected;
        const char* message; ///< checked when not null
    };
    const Row rows[] = {
        // The K2 case: M109 latched the nozzle, which is already at target.
        {"hot nozzle, cold bed", "M109 S140", PrintStartPhase::HEATING_NOZZLE, 488, 1000, 1397,
         1400, PrintStartPhase::HEATING_BED, "Heating Bed..."},
        {"hot bed, cold nozzle", "M190 S100", PrintStartPhase::HEATING_BED, 1000, 1000, 1000, 2100,
         PrintStartPhase::HEATING_NOZZLE, "Heating Nozzle..."},
        {"both heating resolves bed-first", "M109 S210", PrintStartPhase::HEATING_NOZZLE, 300, 600,
         500, 2100, PrintStartPhase::HEATING_BED, nullptr},
        // A firmware's non-heating phase is never relabeled, whatever the heaters read.
        {"HOMING is left alone", "G28", PrintStartPhase::HOMING, 300, 1000, 500, 2100,
         PrintStartPhase::HOMING, nullptr},
    };
    for (const auto& r : rows) {
        DYNAMIC_SECTION(r.what) {
            start_and_settle();
            collector().enable_fallbacks();
            send_gcode_response("PRINT_START");
            send_gcode_response(r.line);
            drain_async_updates();
            REQUIRE(get_current_phase() == r.latched);

            set_all_temps(r.bed, r.bed_target, r.nozzle, r.nozzle_target);
            tick_fallbacks();

            CHECK(get_current_phase() == r.expected);
            if (r.message) {
                CHECK(get_current_message() == r.message);
            }
        }
    }
}

// Proactive heater detection (no firmware signal yet)

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Proactive detection: the heater still short of its target names the phase",
                 "[print][collector][proactive][heating]") {
    // Decidegrees. A heater is heating while temp < target - 50 (5C) and its
    // target is above 0; the bed wins while it is still heating.
    struct Row {
        const char* what;
        int bed, bed_target, nozzle, nozzle_target;
        PrintStartPhase expected;
        const char* message; ///< checked when not null
    };
    const Row rows[] = {
        {"bed at 25%, no nozzle target", 150, 600, 0, 0, PrintStartPhase::HEATING_BED,
         "Heating Bed..."},
        {"bed at 49%", 294, 600, 0, 0, PrintStartPhase::HEATING_BED, nullptr},
        {"bed at 10% of 110C", 110, 1100, 0, 0, PrintStartPhase::HEATING_BED, nullptr},
        {"bed at 50% beats a heating nozzle", 300, 600, 500, 2100, PrintStartPhase::HEATING_BED,
         nullptr},
        {"bed at 80% beats a heating nozzle", 480, 600, 1000, 2100, PrintStartPhase::HEATING_BED,
         nullptr},
        {"bed at 20%, nozzle heating", 200, 600, 500, 2100, PrintStartPhase::HEATING_BED, nullptr},
        {"bed within tolerance hands over to the nozzle", 590, 600, 1000, 2100,
         PrintStartPhase::HEATING_NOZZLE, nullptr},
        {"bed near target, nozzle far", 550, 600, 500, 2100, PrintStartPhase::HEATING_NOZZLE,
         "Heating Nozzle..."},
        {"bed 2C short, nozzle heating", 580, 600, 1000, 2100, PrintStartPhase::HEATING_NOZZLE,
         nullptr},
        {"bed at target, nozzle ramping", 600, 600, 1500, 2100, PrintStartPhase::HEATING_NOZZLE,
         nullptr},
        {"exactly 5C short is not heating", 550, 600, 0, 0, PrintStartPhase::IDLE, nullptr},
        {"5.1C short is heating", 549, 600, 0, 0, PrintStartPhase::HEATING_BED, nullptr},
        {"4.9C short is not heating", 551, 600, 0, 0, PrintStartPhase::IDLE, nullptr},
        {"zero bed target", 250, 0, 0, 0, PrintStartPhase::IDLE, nullptr},
        {"both targets zero", 250, 0, 500, 0, PrintStartPhase::IDLE, nullptr},
        {"zero bed target, nozzle heating", 250, 0, 500, 2100, PrintStartPhase::HEATING_NOZZLE,
         nullptr},
        {"both exactly at target", 600, 600, 2100, 2100, PrintStartPhase::IDLE, nullptr},
        {"both within tolerance", 580, 600, 2070, 2100, PrintStartPhase::IDLE, nullptr},
        {"both overshooting", 620, 600, 2120, 2100, PrintStartPhase::IDLE, nullptr},
    };
    for (const auto& r : rows) {
        DYNAMIC_SECTION(r.what) {
            collector().start();
            drain_async_updates();
            collector().enable_fallbacks();
            reset_collector_to_idle();
            collector().enable_fallbacks();
            REQUIRE(get_current_phase() == PrintStartPhase::IDLE);

            set_all_temps(r.bed, r.bed_target, r.nozzle, r.nozzle_target);
            collector().check_fallback_completion();
            drain_async_updates();

            CHECK(get_current_phase() == r.expected);
            if (r.message) {
                CHECK(get_current_message() == r.message);
            }
        }
    }
}

// Completion Fallback Tests (Layer/Progress Detection)

// The hand-off to printing needs a genuine 0 -> 1 layer edge. The layer subject still holds the
// last print's value until the new print resets it, so only a fresh zero arms the edge.
TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Layer-zero edge: only a fresh layer 0 arms completion",
                 "[print][collector][completion][regression]") {
    lv_subject_t* const layer = state().print_state().get_print_layer_current_subject();
    const auto start_over_layer = [&](int value) {
        lv_subject_set_int(layer, value);
        collector().start();
        drain_async_updates();
    };
    set_all_temps(0, 0, 0, 0);

    start_over_layer(250);
    CHECK_FALSE(collector().has_seen_layer_zero());
    collector().note_current_layer(250);
    CHECK_FALSE(collector().has_seen_layer_zero());
    collector().note_current_layer(0);
    CHECK(collector().has_seen_layer_zero());
    collector().note_current_layer(1);
    CHECK(collector().has_seen_layer_zero());

    collector().stop();
    start_over_layer(250);
    CHECK_FALSE(collector().has_seen_layer_zero());
    collector().note_current_layer(0);
    collector().reset();
    drain_async_updates();
    CHECK_FALSE(collector().has_seen_layer_zero());

    // A slicer's SET_PRINT_STATS_INFO runs before PRINT_START, so the subject may already hold 0
    // and never change.
    collector().stop();
    start_over_layer(0);
    CHECK(collector().has_seen_layer_zero());
}

// AREA C: Sequential Progress Monotonic Guard Tests
// Tests that sequential mode progress never regresses, even when signals
// are re-emitted in a different order (e.g., AD5M firmware re-emitting
// HEATING after bed mesh probing).

/// A sequential profile narrated by "// State:" lines, with a phase object
/// matched on its bare state and two position rules. The engine's
/// sequential-progress, unqualified phase-object and status-signal behaviour
/// is pinned against it.
static const char* const kSequentialStateProfile = R"JSON(
{
  "name": "Sequential states",
  "description": "Sequential test profile",
  "progress_mode": "sequential",
  "signal_formats": [
    {
      "prefix": "// State: ",
      "mappings": {
        "PREPARING...":         { "phase": "INITIALIZING",    "message": "Preparing...",             "progress": 3 },
        "MD5 CHECK":            { "phase": "INITIALIZING",    "message": "Verifying file...",        "progress": 5 },
        "HOMING...":            { "phase": "HOMING",          "message": "Homing axes...",           "progress": 10 },
        "PREPARE CLEANING...":  { "phase": "CLEANING",        "message": "Preparing to clean...",    "progress": 15 },
        "HEATING...":           { "phase": "HEATING_BED",     "message": "Heating...",               "progress": 25 },
        "CLEANING START SOON":  { "phase": "CLEANING",        "message": "Starting nozzle clean...", "progress": 30 },
        "CLEANING...":          { "phase": "CLEANING",        "message": "Cleaning nozzle...",       "progress": 38 },
        "COOLING DOWN...":      { "phase": "CLEANING",        "message": "Cooling for probing...",   "progress": 45 },
        "FINISHING CLEANING...":{ "phase": "CLEANING",        "message": "Finishing clean...",        "progress": 55 },
        "DONE!":                { "phase": "CLEANING",        "message": "Nozzle clean complete",    "progress": 57 },
        "KAMP LEVELING...":     { "phase": "BED_MESH",        "message": "Creating bed mesh...",     "progress": 60 },
        "WAIT FOR TEMPERATURE...": { "phase": "HEATING_NOZZLE", "message": "Reheating...",           "progress": 82 },
        "KAMP PRIMING...":      { "phase": "PURGING",         "message": "Priming nozzle...",        "progress": 90 },
        "PRINTING...":          { "phase": "COMPLETE",         "message": "Starting print...",        "progress": 100 }
      }
    }
  ],
  "response_patterns": [
    {
      "pattern": "// Wait bed temperature to reach (\\d+)",
      "phase": "HEATING_BED",
      "message": "Heating bed to $1\u00b0C...",
      "weight": 15
    },
    {
      "pattern": "// Wait extruder temperature to reach (\\d+)",
      "phase": "HEATING_NOZZLE",
      "message": "Heating nozzle to $1\u00b0C...",
      "weight": 15
    }
  ],
  "phase_object": {
    "object": "operation_context",
    "field": "current_state"
  },
  "state_patterns": [
    {
      "pattern": "HOMING",
      "phase": "HOMING",
      "message": "Homing...",
      "weight": 5
    },
    {
      "pattern": "HEATING",
      "phase": "HEATING_BED",
      "message": "Heating Bed...",
      "weight": 15
    },
    {
      "pattern": "CLEANING",
      "phase": "CLEANING",
      "message": "Cleaning Nozzle...",
      "weight": 20
    },
    {
      "pattern": "LEVELING",
      "phase": "BED_MESH",
      "message": "Bed Mesh...",
      "weight": 25
    },
    {
      "pattern": "MESHING",
      "phase": "BED_MESH",
      "message": "Bed Mesh...",
      "weight": 25
    },
    {
      "pattern": "PARKING",
      "phase": "INITIALIZING",
      "message": "Preparing...",
      "weight": 5
    },
    {
      "pattern": "PRIMING",
      "phase": "PURGING",
      "message": "Priming nozzle...",
      "weight": 10
    },
    {
      "pattern": "PURGING",
      "phase": "PURGING",
      "message": "Priming nozzle...",
      "weight": 10
    },
    {
      "pattern": "PRINTING",
      "phase": "COMPLETE",
      "message": "Starting print...",
      "weight": 100
    },
    {
      "pattern": "FINISHING",
      "phase": "COMPLETE",
      "message": "Starting print...",
      "weight": 100
    }
  ],
  "status_signals": [
    {
      "name": "at_cutter",
      "object": "toolhead",
      "when": [
        { "field": "position", "index": 0, "op": "lt", "value": 0.0 },
        { "field": "position", "index": 1, "op": "lt", "value": 0.0 }
      ],
      "phase": "PURGING",
      "message": "Changing filament...",
      "weight": 30
    },
    {
      "name": "at_chute",
      "object": "toolhead",
      "when": [
        { "field": "position", "index": 1, "op": "gt", "value": 225.0 }
      ],
      "phase": "PURGING",
      "message": "Purging...",
      "weight": 20
    }
  ]
}
)JSON";

/**
 * @brief Test fixture for sequential-profile progress tests
 *
 * Loads kSequentialStateProfile and provides helpers for dispatching G-code
 * responses and reading progress values.
 */
class PrintStartCollectorSequentialFixture : public PrintStartCollectorHeaterFixture {
  public:
    PrintStartCollectorSequentialFixture() {
        auto profile =
            PrintStartProfileTestAccess::parse(nlohmann::json::parse(kSequentialStateProfile));
        REQUIRE(profile != nullptr);
        collector_->set_profile(std::move(profile));
    }
};

// ETA RE-BASELINE TESTS
//
// Reproduced from the K1C capture of 2026-08-19: monitoring started before the
// firmware set heater targets, so the first ETA publish anchored on a
// target-less provisional estimate (215s). Real targets arrived one second
// later and the recompute said 469s, but the strict monotonic guard would clamp
// every subsequent publish back down to 215s for the entire 369s prep. The
// anchor must re-baseline when the weights' inputs change, not just when time
// passes.

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "With a phase toggled off, print details and the countdown still agree",
                 "[print][collector][eta][estimate]") {
    PreprintConfigScope config;
    const int mesh = static_cast<int>(PrintStartPhase::BED_MESH);
    for (int64_t stamp : {1000, 2000}) {
        helix::PreprintEntry e;
        e.total_seconds = 400;
        e.timestamp = stamp;
        e.temp_bucket = 1;
        e.window = helix::PreprintWindow::PrinterEdge;
        e.phase_durations = {{static_cast<int>(PrintStartPhase::HOMING), 20}, {mesh, 150}};
        helix::PreprintPredictor::append_to_config(e);
    }

    set_all_temps(250, 600, 250, 2200); // bed 25/60C, nozzle 25/220C
    PrintPreparationManager details;
    details.set_dependencies(nullptr, &state());
    details.set_option_state_provider(
        [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
    FileMetadata file;
    file.first_layer_bed_temp = 60.0;
    file.first_layer_extr_temp = 220.0;
    details.recalculate_estimate(&file, "countdown.gcode");
    const int shown = lv_subject_get_int(details.get_preprint_estimate_subject());
    REQUIRE(shown == 400 - 150);

    collector().start();
    REQUIRE(PrintStartCollectorTestAccess::get_predicted_total(collector()) == 400.0f);
    collector().note_phase_overrides({{mesh, false}});
    CHECK(static_cast<int>(PrintStartCollectorTestAccess::get_predicted_total(collector())) ==
          shown);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Remaining keeps unfinished heating work after the phase marker passes",
                 "[print][collector][eta]") {
    // K1C capture 2026-08-20: heater targets land first, homing starts while
    // the bed is at 29 of 55C, and both heating phases' durations vanished
    // from the estimate the moment their markers passed - the countdown dove
    // to 205s of a 378s prep and the bar jumped to ~45% twenty seconds in.
    // A heating phase is done when its TARGET IS REACHED, not when the next
    // phase's marker arrives.
    set_all_temps(250, 550, 290, 550); // nozzle 25/55C, bed 29/55C
    collector().start();
    collector().enable_fallbacks();

    // Deterministic history: heating phases carry 90s each, mesh 120s.
    helix::PreprintEntry e;
    e.total_seconds = 300;
    e.timestamp = 1000;
    e.temp_bucket = 1;
    e.phase_durations = {{static_cast<int>(PrintStartPhase::HEATING_NOZZLE), 90},
                         {static_cast<int>(PrintStartPhase::HEATING_BED), 90},
                         {static_cast<int>(PrintStartPhase::HOMING), 15},
                         {static_cast<int>(PrintStartPhase::BED_MESH), 120}};
    PrintStartCollectorTestAccess::load_prediction_entries(collector(), {e});
    auto& rates = ThermalRateManager::instance();
    rates.get_model("extruder").set_default_rate(1.0f);
    rates.get_model("heater_bed").set_default_rate(1.0f);
    drain_async_updates();

    // The chain passes heating and lands in HOMING while both heaters are
    // still mid-climb (bed at 29 of 55C).
    send_gcode_response("M190"); // HEATING_BED marker
    send_gcode_response("M109"); // HEATING_NOZZLE marker
    send_gcode_response("G28");  // HOMING begins - heaters still running

    PrintStartCollectorTestAccess::run_eta_update(collector());
    drain_async_updates();

    // With bed 26C short at ~1s/C the unfinished heating work is ~26s of the
    // bed phase alone; the estimate must still hold most of the prep, so the two
    // 90s heating phases may not count as "completed".
    const int remaining =
        lv_subject_get_int(state().print_state().get_preprint_remaining_subject());
    REQUIRE(remaining > 150);

    // And the bar (total - remaining) must not front-load: 20s into a 300s
    // prep it has no business showing a third.
    const int progress =
        lv_subject_get_int(state().print_state().get_print_start_progress_subject());
    REQUIRE(progress < 30);
}

// MESH ETA EXTRAPOLATION TESTS
//
// AD5X capture in bundle SQJ8SAL7: predictor history never recorded a
// BED_MESH phase, so the weights map carried no mesh key — the mesh under
// way contributed nothing to the estimate and the countdown stayed pinned at
// the pre-telemetry seed (~6s) for a 160s mesh. A phase the printer runs but
// history never mapped still owes its live per-probe extrapolation.

namespace {

/// Start monitoring with deterministic predictor history. Temps sit at
/// target when the heater targets arrive, so the thermal model adds no
/// duration and `durations` become the weights verbatim; the 0→set target
/// rise triggers the recompute that picks the loaded history up.
void start_with_mesh_eta_history(PrintStartCollectorHeaterFixture& f, std::map<int, int> durations,
                                 int total_seconds) {
    f.set_all_temps(250, 0, 500, 0); // no heater targets yet
    f.collector().start();
    f.collector().enable_fallbacks();
    PrintStartCollectorTestAccess::clear_prediction_history(f.collector());

    helix::PreprintEntry e;
    e.total_seconds = total_seconds;
    e.timestamp = 1000;
    e.temp_bucket = 1;
    e.phase_durations = std::move(durations);
    PrintStartCollectorTestAccess::load_prediction_entries(f.collector(), {e});

    auto& rates = ThermalRateManager::instance();
    rates.get_model("extruder").set_default_rate(1.0f);
    rates.get_model("heater_bed").set_default_rate(1.0f);
    f.drain_async_updates();

    // Targets arrive at the current temperatures: zero degrees of climb.
    f.set_all_temps(250, 250, 500, 500);
    f.tick_fallbacks();
}

/// Home, then enter the mesh phase — the markers a stock macro echoes.
void enter_mesh_via_markers(PrintStartCollectorHeaterFixture& f) {
    f.send_gcode_response("G28");
    f.send_gcode_response("BED_MESH_CALIBRATE");
}

/// Two "Probing point N/25" lines `interval` seconds apart: probe #2 arms the
/// per-probe timing telemetry at interval s/probe with 23 probes left.
void arm_probe_telemetry(PrintStartCollectorHeaterFixture& f,
                         helix::sim::SimulatedClock::ManualScope& clock, int interval_s = 6) {
    f.send_gcode_response("Probing point 1/25");
    clock.advance(std::chrono::seconds(interval_s));
    f.send_gcode_response("Probing point 2/25");
}

int published_remaining(PrintStartCollectorHeaterFixture& f) {
    return lv_subject_get_int(f.state().print_state().get_preprint_remaining_subject());
}

} // namespace

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Mesh extrapolation overrides the pre-telemetry seed once telemetry arms",
                 "[print][collector][eta]") {
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));

    start_with_mesh_eta_history(*this,
                                {{static_cast<int>(PrintStartPhase::HOMING), 32},
                                 {static_cast<int>(PrintStartPhase::PURGING), 32}},
                                256);
    enter_mesh_via_markers(*this);

    // Two ticks before probe #2 arms the telemetry: the mesh contributes
    // nothing yet, so both publish the future-purge term alone and the second
    // seeds the monotonic anchor with it.
    PrintStartCollectorTestAccess::run_eta_update(collector());
    drain_async_updates();
    REQUIRE(published_remaining(*this) == 128);
    PrintStartCollectorTestAccess::run_eta_update(collector());
    drain_async_updates();
    REQUIRE(published_remaining(*this) == 128);
    REQUIRE(PrintStartCollectorTestAccess::get_last_remaining(collector()) == 128);

    arm_probe_telemetry(*this, clock);
    PrintStartCollectorTestAccess::run_eta_update(collector());
    drain_async_updates();

    // The seed a pre-telemetry publish left must not pin the first honest
    // extrapolation: 138s of mesh + 128s purge publishes raw, not clamped
    // back to 128.
    REQUIRE(published_remaining(*this) == 266);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Mesh extrapolation with the phase in weights counts once and eases the seed",
                 "[print][collector][eta]") {
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));

    // History DOES map BED_MESH: durations 32/64/32 sum to 128 and the
    // recorded total equals that sum, so each weight*total reproduces its
    // recorded duration exactly.
    start_with_mesh_eta_history(*this,
                                {{static_cast<int>(PrintStartPhase::HOMING), 32},
                                 {static_cast<int>(PrintStartPhase::BED_MESH), 64},
                                 {static_cast<int>(PrintStartPhase::PURGING), 32}},
                                128);
    enter_mesh_via_markers(*this);

    SECTION("no telemetry: the historical mesh duration still applies") {
        PrintStartCollectorTestAccess::run_eta_update(collector());
        drain_async_updates();
        // 64s of predicted mesh (no probes seen yet) + 32s purge.
        REQUIRE(published_remaining(*this) == 96);
    }

    SECTION("telemetry armed: extrapolation replaces the historical duration once") {
        arm_probe_telemetry(*this, clock);
        PrintStartCollectorTestAccess::run_eta_update(collector());
        drain_async_updates();
        // 23 probes at 6s replace the 64s prediction; counting the
        // extrapolation on top of the weight would publish 308.
        REQUIRE(published_remaining(*this) == 170);

        // The mesh's checklist row counts down the same 138s, not the 64s
        // history guess less the 6s spent.
        const auto rows = helix::build_preprint_checklist(collector().checklist_input());
        const auto mesh = std::find_if(rows.begin(), rows.end(), [](const auto& r) {
            return r.phase == PrintStartPhase::BED_MESH;
        });
        REQUIRE(mesh != rows.end());
        REQUIRE(mesh->status == helix::PreprintStepStatus::Current);
        CHECK(mesh->seconds == 138);
    }

    SECTION("telemetry armed after a seed: the anchor releases here too") {
        PrintStartCollectorTestAccess::run_eta_update(collector());
        drain_async_updates();
        REQUIRE(published_remaining(*this) == 96);
        arm_probe_telemetry(*this, clock);
        PrintStartCollectorTestAccess::run_eta_update(collector());
        drain_async_updates();
        // The anchor release must fire for the in-weights extrapolation
        // branch as well, not only the unrecorded-phase one.
        REQUIRE(published_remaining(*this) == 170);
    }
}

// ANCHOR-RELEASE RE-ARMING — every mesh segment gets its own release
//
// The extrapolation anchor release is one-shot per mesh SEGMENT: the flag is
// cleared wherever the probe telemetry is zeroed (phase change, sub-phase
// message change, >30s probe gap, per run), so the second segment's first
// honest extrapolation publishes raw instead of being clamped to whatever
// anchor the first segment (or a provisional seed) left behind. Every case
// below arms a fast first segment (6s/probe -> 266s), then re-arms a slower
// second segment (12s/probe -> 404s honest) and requires the raw 404: with
// the flag left armed the monotonic clamp would freeze the countdown at the
// first segment's value.

// The first mesh extrapolation releases the monotonic anchor once. Every way a mesh segment ends
// must re-arm that release, or the next segment's longer estimate is clamped to the old one.
TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "mesh extrapolation anchor releases again for each new mesh segment",
                 "[print][collector][eta]") {
    enum class End { Reentry, SubPhase, ProbeGap, ProbeAtGap, SecondRun };
    struct Row {
        const char* name;
        End end;
    };
    const Row row =
        GENERATE(Row{"BED_MESH re-entered after a heating hop", End::Reentry},
                 Row{"a new sub-phase message", End::SubPhase}, Row{"a probe gap", End::ProbeGap},
                 Row{"a gap between 'probe at' lines", End::ProbeAtGap},
                 Row{"a second collector run", End::SecondRun});
    INFO(row.name);
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
    if (row.end == End::SubPhase) {
        // Two BED_MESH markers with their own messages, as Snapmaker U1's inspect and level hops.
        collector().set_profile(PrintStartProfileTestAccess::parse(nlohmann::json::parse(R"({
            "name": "mesh-subphase-test",
            "response_patterns": [
                {"pattern": "G28", "phase": "HOMING", "message": "Homing..."},
                {"pattern": "MESH_SEGMENT_A", "phase": "BED_MESH", "message": "First mesh..."},
                {"pattern": "MESH_SEGMENT_B", "phase": "BED_MESH", "message": "Second mesh..."}]
        })")));
    }
    const auto start = [&] {
        start_with_mesh_eta_history(*this,
                                    {{static_cast<int>(PrintStartPhase::HOMING), 32},
                                     {static_cast<int>(PrintStartPhase::PURGING), 32}},
                                    256);
    };
    const auto publish = [&] {
        PrintStartCollectorTestAccess::run_eta_update(collector());
        drain_async_updates();
        return published_remaining(*this);
    };

    start();
    if (row.end == End::SubPhase) {
        send_gcode_response("G28");
        send_gcode_response("MESH_SEGMENT_A");
        arm_probe_telemetry(*this, clock, 6);
    } else if (row.end == End::ProbeAtGap) {
        // The total from the adaptive echo, the timing from two points 6s apart. A repeat
        // sample neither counts nor retimes.
        enter_mesh_via_markers(*this);
        send_gcode_response("// Adapted probe count: 5,5");
        send_gcode_response("probe at 10.0,10.0 is z=0.100");
        clock.advance(std::chrono::seconds(6));
        send_gcode_response("probe at 20.0,10.0 is z=0.110");
        clock.advance(std::chrono::seconds(6));
        send_gcode_response("probe at 20.0,10.0 is z=0.111");
        REQUIRE(PrintStartCollectorTestAccess::get_mesh_probe_total(collector()) == 25);
    } else {
        enter_mesh_via_markers(*this);
        arm_probe_telemetry(*this, clock, 6);
    }
    REQUIRE(publish() == 266); // 23 probes left at 6s + the 128s purge

    switch (row.end) {
    case End::Reentry:
        send_gcode_response("M190 S60");
        send_gcode_response("BED_MESH_CALIBRATE");
        REQUIRE(publish() == 128); // purge only, re-arming the monotonic anchor
        arm_probe_telemetry(*this, clock, 12);
        break;
    case End::SubPhase:
        send_gcode_response("MESH_SEGMENT_B");
        arm_probe_telemetry(*this, clock, 12);
        break;
    case End::ProbeGap:
        clock.advance(std::chrono::seconds(31));
        arm_probe_telemetry(*this, clock, 12);
        break;
    case End::ProbeAtGap:
        clock.advance(std::chrono::seconds(31));
        send_gcode_response("probe at 30.0,30.0 is z=0.090");
        clock.advance(std::chrono::seconds(12));
        send_gcode_response("probe at 40.0,30.0 is z=0.095");
        break;
    case End::SecondRun:
        collector().stop();
        start();
        // Entering a mesh clears the latch too, so the per-run reset is read here.
        REQUIRE_FALSE(PrintStartCollectorTestAccess::is_mesh_extrapolation_armed(collector()));
        enter_mesh_via_markers(*this);
        REQUIRE(publish() == 128);
        REQUIRE(publish() == 128);
        REQUIRE(PrintStartCollectorTestAccess::get_last_remaining(collector()) == 128);
        arm_probe_telemetry(*this, clock, 12);
        break;
    }
    REQUIRE(publish() == 404); // 23 probes at 12s + the purge, published raw
}

// Timeout fallbacks (elapsed time and predictions set through
// PrintStartCollectorTestAccess)

// Without a prediction the fallback timeout is 300s and needs both heaters within 2C of a non-zero
// target; a prediction stretches it to 1.5x. Sign of work (a line, a status rule) holds it open.
// The ceiling, max(2.5x prediction, 1800s), ignores the heaters but waits out a printer that is
// still narrating, up to twice the ceiling.
TEST_CASE_METHOD(PrintStartCollectorHeaterFixture, "When a timeout declares the pre-print over",
                 "[print][collector][timeout][ceiling][sequential][k2]") {
    struct Step {
        bool done = false;  // COMPLETE after this step
        int elapsed = -1;   // set the elapsed seconds
        int wait = 0;       // advance the clock
        int quiet_ago = -1; // the printer last spoke this long ago
        const char* line = nullptr;
        int bed = -1;        // new bed reading, decidegrees
        double rule_bed = 0; // heater_bed status frame: temperature
        double rule_target = 0;
        int repeat = 1;
    };
    struct Row {
        const char* name;
        float predicted;
        std::vector<Step> steps;
        int bed = 1050, bed_target = 1050, nozzle = 2650, nozzle_target = 2650;
        bool sequential = false;
    };
    const char* const soak = "// waiting for chamber";
    const std::vector<Row> rows = {
        {.name = "nozzle target still 0 (AD5M ABS)",
         .predicted = 0,
         .steps = {{.elapsed = 400}},
         .nozzle = 500,
         .nozzle_target = 0},
        {.name = "nozzle hot but target 0",
         .predicted = 0,
         .steps = {{.elapsed = 400}},
         .nozzle = 2610,
         .nozzle_target = 0},
        {.name = "both near, past 300s",
         .predicted = 0,
         .steps = {{.done = true, .elapsed = 310}},
         .nozzle = 2640},
        {.name = "nozzle 1C short counts as at target",
         .predicted = 0,
         .steps = {{.done = true, .elapsed = 400}},
         .nozzle = 2640},
        {.name = "prediction 500s: not before 750s", .predicted = 500, .steps = {{.elapsed = 400}}},
        {.name = "prediction 500s: fires past 750s",
         .predicted = 500,
         .steps = {{.done = true, .elapsed = 760}}},
        {.name = "prediction 400s: ceiling not reached at 950s",
         .predicted = 400,
         .steps = {{.elapsed = 950}},
         .nozzle = 500,
         .nozzle_target = 0},
        {.name = "prediction 400s: ceiling ignores temperature",
         .predicted = 400,
         .steps = {{.done = true, .elapsed = 1850}},
         .nozzle = 500,
         .nozzle_target = 0},
        {.name = "no prediction: 1800s ceiling",
         .predicted = 0,
         .steps = {{.done = true, .elapsed = 1850}},
         .nozzle = 500,
         .nozzle_target = 0},
        {.name = "a bed at 94.6 of 105 is still heating",
         .predicted = 180,
         .steps = {{.elapsed = 390}},
         .bed = 946,
         .nozzle = 1400,
         .nozzle_target = 1400},
        {.name = "a bed within 2C completes",
         .predicted = 180,
         .steps = {{.done = true, .elapsed = 390}},
         .bed = 1040,
         .nozzle = 1400,
         .nozzle_target = 1400},
        {.name = "a bed stuck 5C short is not at target",
         .predicted = 180,
         .steps = {{.elapsed = 1000}},
         .bed = 1000,
         .nozzle = 1400,
         .nozzle_target = 1400},
        {.name = "the ceiling ends a heater that never settles",
         .predicted = 180,
         .steps = {{.elapsed = 1790}, {.done = true, .wait = 20, .bed = 1010}},
         .bed = 1000,
         .nozzle = 1400,
         .nozzle_target = 1400},
        {.name = "the same without a prediction",
         .predicted = 0,
         .steps = {{.elapsed = 1790}, {.done = true, .wait = 20, .bed = 1010}},
         .bed = 1000,
         .nozzle = 1400,
         .nozzle_target = 1400},
        {.name = "the ceiling waits for narration to stop",
         .predicted = 180,
         .steps = {{.elapsed = 1700, .wait = 60, .line = soak},
                   {.wait = 60, .line = soak, .repeat = 5},
                   {.wait = 60},
                   {.done = true, .wait = 31}},
         .bed = 1000},
        {.name = "the same wait without a prediction",
         .predicted = 0,
         .steps = {{.elapsed = 1700, .wait = 60, .line = soak},
                   {.wait = 60, .line = soak, .repeat = 5},
                   {.wait = 60},
                   {.done = true, .wait = 31}},
         .bed = 1000},
        {.name = "twice the ceiling stops waiting for quiet",
         .predicted = 180,
         .steps = {{.elapsed = 3590, .line = soak}, {.done = true, .wait = 20, .line = soak}},
         .bed = 1000},
        {.name = "a 1000s prediction stretches the ceiling to 2500s",
         .predicted = 1000,
         .steps = {{.elapsed = 1840}, {.wait = 10, .bed = 1010}, {.done = true, .elapsed = 2510}},
         .bed = 1000},
        {.name = "a status rule is not a line the ceiling waits out",
         .predicted = 180,
         .steps = {{.done = true, .elapsed = 1850, .rule_bed = 100.0, .rule_target = 105.0}},
         .bed = 1000},
        {.name = "a status rule holds the timeout for 90s",
         .predicted = 0,
         .steps = {{.elapsed = 400, .rule_bed = 23.5, .rule_target = 60.0},
                   {.done = true, .wait = 91}}},
        {.name = "spoke 10s ago", .predicted = 0, .steps = {{.elapsed = 400, .quiet_ago = 10}}},
        {.name = "quiet for 300s",
         .predicted = 0,
         .steps = {{.done = true, .elapsed = 400, .quiet_ago = 300}}},
        {.name = "a talking K2 outlives a short prediction",
         .predicted = 185,
         .steps = {{.elapsed = 1100, .quiet_ago = 3}}},
        {.name = "a probe line is activity",
         .predicted = 0,
         .steps = {{.elapsed = 400, .line = "// probe at 100.000,100.000 is z=-0.031000"}}},
        {.name = "a signal-format line is activity",
         .predicted = 180,
         .steps = {{.elapsed = 600, .line = "// State: CLEANING..."}},
         .nozzle = 2200,
         .nozzle_target = 2200,
         .sequential = true},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.name) {
            helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
            if (row.sequential) {
                collector().set_profile(PrintStartProfileTestAccess::parse(
                    nlohmann::json::parse(kSequentialStateProfile)));
            }
            set_all_temps(row.bed, row.bed_target, row.nozzle, row.nozzle_target);
            collector().start();
            drain_async_updates();
            reset_collector_to_idle();
            collector().enable_fallbacks();
            PrintStartCollectorTestAccess::set_predicted_total(collector(), row.predicted);

            int index = 0;
            for (const Step& step : row.steps) {
                for (int i = 0; i < step.repeat; ++i, ++index) {
                    CAPTURE(index);
                    if (step.elapsed >= 0) {
                        PrintStartCollectorTestAccess::set_elapsed_seconds(collector(),
                                                                           step.elapsed);
                    }
                    clock.advance(std::chrono::seconds(step.wait));
                    if (step.quiet_ago >= 0) {
                        PrintStartCollectorTestAccess::set_last_activity_seconds_ago(
                            collector(), step.quiet_ago);
                    }
                    if (step.line != nullptr) {
                        send_gcode_response(step.line);
                    }
                    if (step.bed >= 0) {
                        set_all_temps(step.bed, row.bed_target, row.nozzle, row.nozzle_target);
                    }
                    if (step.rule_target > 0) {
                        client().dispatch_status_update(
                            {{"heater_bed",
                              {{"temperature", step.rule_bed}, {"target", step.rule_target}}}});
                        drain_async_updates();
                        REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);
                    }
                    // A heating bed takes the proactive branch on the first tick, which returns
                    // before the completion checks.
                    tick_fallbacks();
                    tick_fallbacks();
                    REQUIRE((get_current_phase() == PrintStartPhase::COMPLETE) == step.done);
                }
            }
        }
    }
}

/**
 * A heater short of its target is still heating, however far past the
 * prediction the clock has run, so the timeout waits for the target itself
 * rather than a fraction of it. Numbers are a Centauri Carbon cold start
 * predicted at 180s: 390s in, its 105C bed reads 94.6 with most of a ~620s
 * pre-print still to run.
 */

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A heater cycling under its target is not climbing",
                 "[print][collector][timeout]") {
    // A bed held near its target swings a degree or so for as long as it is
    // held. Only a reading above the highest yet under the current target is
    // progress toward it.
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
    set_all_temps(950, 1050, 2650, 2650);
    collector().start();
    drain_async_updates();
    reset_collector_to_idle();
    collector().enable_fallbacks();
    PrintStartCollectorTestAccess::set_predicted_total(collector(), 0.0f);
    PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 400);

    const auto tick_after = [&](int seconds, int bed, int bed_target) {
        clock.advance(std::chrono::seconds(seconds));
        set_all_temps(bed, bed_target, 2650, 2650);
        tick_fallbacks();
    };

    // The approach, each reading a new high: 95.0, 99.0, 103.0 of 105.
    tick_after(0, 950, 1050);
    tick_after(30, 990, 1050);
    tick_after(30, 1030, 1050);
    REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);

    SECTION("a swing back up to the highest reading is not a climb") {
        tick_after(60, 1020, 1050);
        REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);
        tick_after(60, 1030, 1050);
        REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
    }

    SECTION("a new high under the target is still a climb") {
        tick_after(60, 1020, 1050);
        tick_after(60, 1040, 1050);
        REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);
        tick_after(91, 1040, 1050);
        REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
    }

    SECTION("a new target starts its own highest reading") {
        // Held at 104.0, set to cool toward 60, then set back to 105.
        tick_after(40, 1040, 1050);
        tick_after(40, 1000, 600);
        tick_after(40, 1000, 1050);
        tick_after(40, 1010, 1050);
        tick_after(40, 1030, 1050);
        REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);
    }
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "The generic profile moves a soak out of bed heating and keeps it there",
                 "[print][collector][soak]") {
    REQUIRE(PrintStartProfile::load_default()->name() == "Generic");
    set_all_temps(300, 1050, 2650, 2650);
    collector().start();
    drain_async_updates();
    reset_collector_to_idle();
    collector().enable_fallbacks();

    // The generic heating_bed rule enters bed heating on the climb.
    client().dispatch_status_update({{"heater_bed", {{"temperature", 30.0}, {"target", 105.0}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);

    SECTION("a soak narrated once the bed arrives") {
        set_bed_temps(1050, 1050);
        client().dispatch_status_update(
            {{"heater_bed", {{"temperature", 105.0}, {"target", 105.0}}}});
        client().dispatch_status_update(
            {{"display_status", {{"message", "Bed soak - 2 minutes remaining"}}}});
        drain_async_updates();
        REQUIRE(get_current_phase() == PrintStartPhase::SOAKING);

        // The bed sags past the 2C band during the dwell: the heating_bed rule
        // re-arms and holds again, and the temperature tick sees a heating bed.
        const std::string soak_message = get_current_message();
        set_bed_temps(1020, 1050);
        client().dispatch_status_update(
            {{"heater_bed", {{"temperature", 102.0}, {"target", 105.0}}}});
        drain_async_updates();
        tick_fallbacks();
        CHECK(get_current_phase() == PrintStartPhase::SOAKING);
        CHECK(get_current_message() == soak_message);
    }

    SECTION("a chamber wait while the bed is still climbing") {
        send_gcode_response("// waiting for chamber");
        REQUIRE(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);

        // Heater correction relabels only a heating phase, so the live bed
        // shortfall leaves the wait alone.
        set_bed_temps(600, 1050);
        tick_fallbacks();
        CHECK(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
    }
}

// Snapmaker U1 sub-phase counter: the U1 routes multiple distinct
// probe operations (Inspecting Bed, Detecting Plate, the bed mesh proper)
// through one BED_MESH phase enum, switching only the message between them. The
// probe counter must reset between sub-phases so the displayed "(N/M)" doesn't
// accumulate to "(20/16)". Sub-phase action codes are the REAL ones captured
// from the U1 gcode_store on 2026-06-18 (PRINT_BED_DETECTING → "Inspecting
// bed...", DETECT_PLATE → "Detecting plate...").

namespace {
class SnapmakerCollectorFixture : public PrintStartCollectorHeaterFixture {
  public:
    SnapmakerCollectorFixture() {
        collector_->set_profile(PrintStartProfile::load("snapmaker_u1"));
    }

    void feed_gcode(const std::string& line) {
        nlohmann::json msg = {{"method", "notify_gcode_response"}, {"params", {line}}};
        client().dispatch_method_callback("notify_gcode_response", msg);
        drain_async_updates();
    }
};
} // namespace

// Snapmaker U1 pre-print phase reconciliation (issue #991-adjacent)
//
// The U1's firmware sets print_stats.state="printing" the instant the SD job
// opens, then idles for ~90s before emitting its first real action code. The
// pre-print sequence is signalled via two action-code verb forms — "// Success:
// Set action code X" and "// Success: Changed main state to PRINTING with
// action X" — in the real order captured 2026-06-18:
// PRINT_BED_DETECTING → PRINT_SWITCH_CHECKING → PRINT_AUTO_FEEDING → DETECT_PLATE
// → (silent clean + mesh + prime) → PRINT_PREEXTRUDING (on tool-change). The
// signal-less clean/mesh/prime stretch does NOT get a temps-ready timer:
// heater targets are set and cleared throughout (ext_target=0 during the early
// idle gap), so temps-ready fires unreliably. So:
//   1. The profile must carry NO silent_progression entries — a temps-ready
//      timer would announce "Purging..." ~45s before the printer homes.
//   2. Once a real firmware signal has been seen, the proactive temperature
//      heuristic must not regress the displayed phase back to the generic
//      "Preparing Print..." (INITIALIZING) — the firmware is authoritative.
// Verified against live capture on U1 @ 192.168.30.103, 2026-06-11.

// Snapmaker U1: the mesh announces itself in three action codes, a 60 s bed
// soak (BED_PREHEATING), four corner probes (BED_PRESCANNING), then the mesh
// (BED_LEVELING). G28 Z prints "// z offset:" 1 ms after BED_LEVELING; that
// Z touch must not drag the display back to homing, and the corner probes must
// not count as mesh points. Lines from the console of a U1 print on 2026-10-16
// (gcode_store 21:54:52.876 .. 21:55:39.041).

TEST_CASE_METHOD(SnapmakerCollectorFixture,
                 "Snapmaker U1: BED_LEVELING restarts the count the corner pre-scan used",
                 "[print][collector][snapmaker][bed_mesh]") {
    collector().start();
    drain_async_updates();

    feed_gcode("// trigger_mcu_pos: {'stepper_x': -34502, 'stepper_y': -35786}");
    feed_gcode("// z offset: -0.05");
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    REQUIRE(get_current_message() == "Probing Z...");

    feed_gcode("// Success: Set action code BED_PREHEATING");
    REQUIRE(get_current_phase() == PrintStartPhase::SOAKING);
    feed_gcode("// Bed preheating: 59s left");
    REQUIRE(get_current_phase() == PrintStartPhase::SOAKING);

    feed_gcode("// Success: Set action code BED_PRESCANNING");
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    for (const char* line : {"// probe at x: 14.999, y: 15.001 is z=-0.053333",
                             "// probe at x: 14.999, y: 15.001 is z=-0.055833",
                             "// probe at x: 254.999, y: 15.001 is z=-0.648333",
                             "// probe at x: 254.999, y: 15.001 is z=-0.649167",
                             "// probe at x: 254.999, y: 255.001 is z=-0.152500",
                             "// probe at x: 254.999, y: 255.001 is z=-0.157500",
                             "// probe at x: 14.999, y: 255.001 is z=-0.100000",
                             "// probe at x: 14.999, y: 255.001 is z=-0.097500"}) {
        feed_gcode(line);
    }
    REQUIRE(get_current_message() == "Validating bed mesh (4)");

    feed_gcode("// Success: Set action code BED_LEVELING");
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    REQUIRE(get_current_message() == "Bed mesh...");
    REQUIRE(PrintStartCollectorTestAccess::get_mesh_probe_current(collector()) == 0);

    // G28 Z re-bases the mesh; the label stays on the mesh.
    feed_gcode("// z offset: -0.05");
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    REQUIRE(get_current_message() == "Bed mesh...");

    feed_gcode("// probe at x: 33.742, y: 28.487 is z=-0.085000");
    feed_gcode("// probe at x: 33.742, y: 28.487 is z=-0.080000");
    REQUIRE(get_current_message() == "Bed mesh (1)");
    feed_gcode("// probe at x: 74.442, y: 28.487 is z=-0.063333");
    REQUIRE(get_current_message() == "Bed mesh (2)");
}

// Snapmaker U1: M109/M190 run after DETECT_PLATE with no action code of their
// own, and the bed warms concurrently with the whole announced sequence. The
// heater only owns the label while a wait reports ("B:45.2 /100.0 T0:...",
// once a second), since that wait blocks everything else. A phase signal ends
// the wait at once; otherwise the first fallback tick after the reports stop
// gives the announced phase back. A stray line mid-wait changes nothing.

namespace {
/// The print's file behind a ranged-read transfers API, as the wait-line
/// reads see it, for as long as this lives.
class ServedPrint {
  public:
    ServedPrint(MoonrakerClientMock& client, PrinterState& state, const std::string& filename)
        : transfers{client, ""}, api_{client, state, transfers}, previous_(get_moonraker_api()) {
        set_moonraker_api(&api_);
        lv_subject_set_string(state.print_state().get_print_filename_subject(), filename.c_str());
    }
    ~ServedPrint() {
        set_moonraker_api(previous_);
    }
    ServedPrint(const ServedPrint&) = delete;
    ServedPrint& operator=(const ServedPrint&) = delete;

    ArchiveTransfers transfers;

  private:
    ArchiveMoonrakerAPIMock api_;
    IMoonrakerAPI* previous_;
};

class SnapmakerHeaterWaitFixture : public SnapmakerCollectorFixture {
  public:
    SnapmakerHeaterWaitFixture() {
        collector().start();
        drain_async_updates();
        collector().enable_fallbacks();
        feed_gcode("// Success: Set action code DETECT_PLATE");
    }

    void tick() {
        tick_fallbacks();
    }

    void set_chamber(int temp_decideg, int target_decideg) {
        lv_subject_set_int(state().temperature_state().get_chamber_temp_subject(), temp_decideg);
        lv_subject_set_int(state().temperature_state().get_chamber_target_subject(),
                           target_decideg);
    }

    /// A chamber heater whose backend reports refusals and its own waits.
    void use_appliance_chamber() {
        auto& temps = state().temperature_state();
        temps.set_chamber_heater_name("heater_generic dragonbreath");
        temps.set_chamber_diagnostics_source("dragonbreath", "dragonbreath", "");
    }
    void refuse_chamber_target() {
        state().temperature_state().update_from_status({{"dragonbreath",
                                                         {{"protocol_error_code", "countermanded"},
                                                          {"protocol_error_seq", 1},
                                                          {"protocol_error_target", 60.0}}}});
    }
    void report_for(int seconds) {
        for (int t = 0; t < seconds; ++t) {
            clock_.advance(std::chrono::seconds(1));
            feed_gcode("B:100.0 /100.0 T0:210.0 /210.0");
            tick();
        }
    }

    int chamber_wait_flag() {
        return lv_subject_get_int(state().print_state().get_print_start_chamber_wait_subject());
    }

    helix::sim::SimulatedClock::ManualScope clock_{helix::sim::SimSpeed::of(1.0)};
};
} // namespace

TEST_CASE_METHOD(SnapmakerHeaterWaitFixture,
                 "Snapmaker U1: a wait shows the nozzle while it is short, then the bed",
                 "[print][collector][snapmaker][heater_wait]") {
    // M109 with the bed far below its target behind it, then M190 straight after.
    const auto report_for = [&](int nozzle, int target, int seconds) {
        for (int s = 0; s < seconds; ++s) {
            clock_.advance(std::chrono::seconds(1));
            set_all_temps(/*bed*/ 450, 1000, nozzle, target);
            char report[64];
            std::snprintf(report, sizeof(report), "B:45.0 /100.0 T0:%.1f /%.1f", nozzle / 10.0,
                          target / 10.0);
            feed_gcode(report);
        }
        tick();
    };
    for (int nozzle : {1700, 2060, 2070, 2079}) {
        report_for(nozzle, 2100, 5);
        INFO("nozzle=" << nozzle);
        REQUIRE(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
    }

    // Within 2C the nozzle has arrived. That report is the M109's last; only one after it moves
    // the label to the bed.
    report_for(2085, 2100, 1);
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
    report_for(2090, 2100, 1);
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);

    // A cooling nozzle is not short of its target.
    report_for(1947, 1700, 1);
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);
}

TEST_CASE_METHOD(SnapmakerHeaterWaitFixture,
                 "Snapmaker U1: a chamber wait with the bed and nozzle ready shows the chamber",
                 "[print][collector][snapmaker][heater_wait]") {
    // TEMPERATURE_WAIT on a heater_generic reports only heaters with a gcode
    // id, so the chamber shows up in the live subjects, not in the line.
    set_all_temps(/*bed*/ 1000, 1000, /*ext*/ 2100, 2100);
    set_chamber(300, 600);
    feed_gcode("B:100.0 /100.0 T0:210.0 /210.0");
    tick();
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
    REQUIRE(get_current_message() == "Waiting for chamber 30 / 60°C");
    CHECK(chamber_wait_flag() == 1);

    clock_.advance(std::chrono::seconds(5));
    tick();
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    CHECK(chamber_wait_flag() == 0);
}

// The U1 sequence behind the chamber prompt: M109 waits for the nozzle, then
// the slicer's TEMPERATURE_WAIT SENSOR="heater_generic dragonbreath"
// MINIMUM=35 waits on a chamber whose heater target the box zeroed. The
// reports never name the chamber, and nothing sets a chamber target.
TEST_CASE_METHOD(
    SnapmakerHeaterWaitFixture,
    "Snapmaker U1: a chamber wait with the heater off shows the chamber and not the nozzle",
    "[print][collector][snapmaker][heater_wait][chamber_wait]") {
    use_appliance_chamber();
    refuse_chamber_target();
    set_chamber(280, 0);
    set_all_temps(/*bed*/ 1000, 1000, /*ext*/ 1500, 2100);
    for (int t = 0; t < 3; ++t) {
        clock_.advance(std::chrono::seconds(1));
        feed_gcode("B:100.0 /100.0 T0:150.0 /210.0");
        tick();
    }
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);

    // The nozzle arrives; M109 settles and the chamber wait takes over the
    // same once-a-second report.
    set_all_temps(/*bed*/ 1000, 1000, /*ext*/ 2100, 2100);
    for (int t = 0; t < 3; ++t) {
        clock_.advance(std::chrono::seconds(1));
        feed_gcode("B:100.0 /100.0 T0:210.0 /210.0");
        tick();
    }
    INFO("message=" << get_current_message());
    CHECK(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
    CHECK(chamber_wait_flag() == 0);

    for (int t = 0; t < 4; ++t) {
        clock_.advance(std::chrono::seconds(1));
        feed_gcode("B:100.0 /100.0 T0:210.0 /210.0");
        tick();
    }
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
    CHECK(get_current_message() == "Waiting for chamber 28°C");
    CHECK(chamber_wait_flag() == 1);

    SECTION("the label follows the chamber") {
        set_chamber(291, 0);
        clock_.advance(std::chrono::seconds(1));
        feed_gcode("B:100.0 /100.0 T0:210.0 /210.0");
        tick();
        CHECK(get_current_message() == "Waiting for chamber 29°C");
        CHECK(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
    }

    SECTION("the reports stopping gives the announced phase back") {
        clock_.advance(std::chrono::seconds(5));
        tick();
        CHECK(get_current_phase() == PrintStartPhase::BED_MESH);
        CHECK(chamber_wait_flag() == 0);
    }
}

// A slicer that sends no M141, or a glue that reports no refusal: the heater
// sits at 0 and TEMPERATURE_WAIT SENSOR="heater_generic dragonbreath" waits.
TEST_CASE_METHOD(SnapmakerHeaterWaitFixture,
                 "a TEMPERATURE_WAIT on the chamber heater at target 0 is a chamber stall",
                 "[print][collector][heater_wait][chamber_wait]") {
    use_appliance_chamber();
    set_chamber(280, 0);
    set_all_temps(/*bed*/ 1000, 1000, /*ext*/ 2100, 2100);
    report_for(6);
    CHECK(get_current_phase() == PrintStartPhase::BED_MESH);

    SECTION("the line names the chamber heater, and the wait takes over a soak") {
        feed_gcode("// Success: Set action code BED_PREHEATING");
        REQUIRE(get_current_phase() == PrintStartPhase::SOAKING);
        PrintStartCollectorTestAccess::answer_wait_line(
            collector(), helix::classify_wait_line(
                             "TEMPERATURE_WAIT SENSOR=\"heater_generic dragonbreath\" MINIMUM=35"));
        report_for(2);
        CHECK(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
        CHECK(get_current_message() == "Waiting for chamber 28°C");
        CHECK(chamber_wait_flag() == 1);
    }

    SECTION("a passive soak on a separate chamber sensor is not a heater stall") {
        state().temperature_state().set_chamber_sensor_name("temperature_sensor chamber");
        PrintStartCollectorTestAccess::answer_wait_line(
            collector(), helix::classify_wait_line(
                             "TEMPERATURE_WAIT SENSOR=\"temperature_sensor chamber\" MINIMUM=40"));
        report_for(2);
        CHECK(get_current_phase() == PrintStartPhase::BED_MESH);
        CHECK(chamber_wait_flag() == 0);
    }

    SECTION("a probe coil's wait is not the chamber's") {
        PrintStartCollectorTestAccess::answer_wait_line(
            collector(),
            helix::classify_wait_line(
                "TEMPERATURE_WAIT SENSOR=\"temperature_probe beacon_coil\" MINIMUM=40"));
        report_for(2);
        CHECK(get_current_phase() == PrintStartPhase::BED_MESH);
        CHECK(chamber_wait_flag() == 0);
    }
}

// The read goes through the real query and ranged download. Klipper reports
// file_position at the START of a line until its command returns, so the
// waiting line is the one that starts there, not the one that ends there.
TEST_CASE_METHOD(SnapmakerHeaterWaitFixture,
                 "the chamber wait line is read at the print position, not before it",
                 "[print][collector][heater_wait][chamber_wait][wait_line]") {
    const std::string file = "G28\nM106 S0\n"
                             "TEMPERATURE_WAIT SENSOR=\"heater_generic dragonbreath\" MINIMUM=35 "
                             "; comment\nG90\n";
    const size_t pos = file.find("TEMPERATURE_WAIT");
    ArchiveTransfers transfers{client(), ""};
    transfers.put("u1_print.gcode", file);
    ArchiveMoonrakerAPIMock api{client(), state(), transfers};
    IMoonrakerAPI* const previous_api = get_moonraker_api();
    set_moonraker_api(&api);
    struct RestoreApi {
        IMoonrakerAPI* api;
        ~RestoreApi() {
            set_moonraker_api(api);
        }
    } restore{previous_api};
    lv_subject_set_string(state().print_state().get_print_filename_subject(), "u1_print.gcode");
    client().set_object_status("virtual_sdcard", {{"file_position", pos}});

    use_appliance_chamber();
    set_chamber(280, 0);
    set_all_temps(/*bed*/ 1000, 1000, /*ext*/ 2100, 2100);
    report_for(6);
    REQUIRE(transfers.ranges == 1);
    report_for(2);
    CHECK(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
    CHECK(chamber_wait_flag() == 1);
}

// The nozzle sits inside the at-target band while the bed is far short, so a
// guess says bed. The command at the print position says otherwise when it
// can be read, and only then.
TEST_CASE_METHOD(SnapmakerHeaterWaitFixture,
                 "a heater wait shows the heater its command names, else the guess",
                 "[print][collector][heater_wait][wait_line]") {
    ServedPrint print{client(), state(), "u1_print.gcode"};
    ArchiveTransfers& transfers = print.transfers;
    set_all_temps(/*bed*/ 450, 1000, /*ext*/ 2090, 2100);

    const auto wait_on = [&](const std::string& command) {
        const std::string file = "G28\n" + command + "\nG90\n";
        transfers.put("u1_print.gcode", file);
        client().set_object_status("virtual_sdcard", {{"file_position", file.find(command)}});
        report_for(2);
    };

    SECTION("M109 is the nozzle") {
        wait_on("M109 S210");
        REQUIRE(transfers.ranges == 1);
        CHECK(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
    }
    SECTION("a TEMPERATURE_WAIT on an extruder is the nozzle") {
        wait_on("TEMPERATURE_WAIT SENSOR=extruder MINIMUM=205");
        CHECK(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
    }
    SECTION("a command that is no wait leaves the guess") {
        wait_on("G4 P1000");
        REQUIRE(transfers.ranges == 1);
        CHECK(get_current_phase() == PrintStartPhase::HEATING_BED);
    }
    SECTION("a failed read leaves the guess, and the wait stops asking") {
        transfers.fail_ranges = true;
        wait_on("M109 S210");
        REQUIRE(transfers.ranges == 1);
        CHECK(get_current_phase() == PrintStartPhase::HEATING_BED);
        const int queries = client().call_count("printer.objects.query");
        report_for(3);
        CHECK(client().call_count("printer.objects.query") == queries);
        CHECK(get_current_phase() == PrintStartPhase::HEATING_BED);
    }
    SECTION("a transfers API without ranged reads is never asked where the print is") {
        transfers.ranged = false;
        const int queries = client().call_count("printer.objects.query");
        wait_on("M109 S210");
        CHECK(client().call_count("printer.objects.query") == queries);
        CHECK(transfers.ranges == 0);
        CHECK(get_current_phase() == PrintStartPhase::HEATING_BED);
    }
    SECTION("the position moving mid-wait reads the next command") {
        const std::string file = "M109 S170\nM190 S100\nG90\n";
        transfers.put("u1_print.gcode", file);
        set_all_temps(/*bed*/ 450, 1000, /*ext*/ 1990, 1700);
        client().set_object_status("virtual_sdcard", {{"file_position", 0}});
        report_for(2);
        REQUIRE(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
        // The reports go on without a gap; one tick reads the move, the next shows it.
        set_all_temps(/*bed*/ 450, 1000, /*ext*/ 1700, 1700);
        client().set_object_status("virtual_sdcard", {{"file_position", file.find("M190")}});
        report_for(2);
        CHECK(transfers.ranges == 2);
        CHECK(get_current_phase() == PrintStartPhase::HEATING_BED);
    }
}

// An answer for a wait that has ended, or for the previous print, describes
// a command no longer running. Both reads are async, so either can land late.
TEST_CASE_METHOD(SnapmakerHeaterWaitFixture, "a wait line answered after its wait ended is dropped",
                 "[print][collector][heater_wait][wait_line]") {
    ServedPrint print{client(), state(), "u1_print.gcode"};
    const std::string file = "M109 S210\nG4 P1000\nG90\n";
    print.transfers.put("u1_print.gcode", file);
    set_all_temps(/*bed*/ 450, 1000, /*ext*/ 2090, 2100);
    const auto kind = [&]() { return PrintStartCollectorTestAccess::wait_line_kind(collector()); };
    const auto end_wait = [&]() {
        clock_.advance(std::chrono::seconds(5));
        tick();
    };

    SECTION("a ranged read still out when the wait ends") {
        print.transfers.hold_from = 1;
        client().set_object_status("virtual_sdcard", {{"file_position", 0}});
        report_for(1);
        REQUIRE(print.transfers.held.size() == 1);
        end_wait();
        print.transfers.release_held();
        drain_async_updates();
        CHECK_FALSE(kind());
    }

    SECTION("a ranged read still out when the next print starts") {
        print.transfers.hold_from = 1;
        client().set_object_status("virtual_sdcard", {{"file_position", 0}});
        report_for(1);
        REQUIRE(print.transfers.held.size() == 1);
        collector().stop();
        collector().start();
        drain_async_updates();
        print.transfers.release_held();
        drain_async_updates();
        CHECK_FALSE(kind());
    }

    SECTION("a position query still out when the wait ends") {
        client().set_object_status("virtual_sdcard", {{"file_position", 0}});
        client().defer_next("printer.objects.query");
        clock_.advance(std::chrono::seconds(1));
        feed_gcode("B:45.0 /100.0 T0:209.0 /210.0");
        REQUIRE_FALSE(kind());
        end_wait();
        // The next wait stands at G4. The held answer, fired now, says M109.
        client().set_object_status("virtual_sdcard", {{"file_position", file.find("G4")}});
        report_for(1);
        REQUIRE(kind() == helix::WaitKind::Other);
        client().set_object_status("virtual_sdcard", {{"file_position", 0}});
        client().fire_deferred("printer.objects.query");
        drain_async_updates();
        CHECK(kind() == helix::WaitKind::Other);
    }
}

TEST_CASE("the heater a wait command names", "[print][collector][wait_line]") {
    using helix::classify_wait_line;
    const std::string heater = "heater_generic dragonbreath";
    const auto named = [&](const char* line) {
        return PrintStartCollector::heater_waited_on(classify_wait_line(line), heater);
    };
    CHECK(named("M109 S210") == PrintStartPhase::HEATING_NOZZLE);
    CHECK(named("M109 S170 T2") == PrintStartPhase::HEATING_NOZZLE);
    CHECK(named("M190 S100") == PrintStartPhase::HEATING_BED);
    CHECK(named("M191 S60") == PrintStartPhase::HEATING_CHAMBER);
    CHECK_FALSE(PrintStartCollector::heater_waited_on(classify_wait_line("M191 S60"), ""));
    CHECK(named("TEMPERATURE_WAIT SENSOR=heater_bed MINIMUM=95") == PrintStartPhase::HEATING_BED);
    CHECK(named("TEMPERATURE_WAIT SENSOR=extruder2 MINIMUM=200") ==
          PrintStartPhase::HEATING_NOZZLE);
    CHECK(named("TEMPERATURE_WAIT SENSOR=\"heater_generic dragonbreath\" MINIMUM=35") ==
          PrintStartPhase::HEATING_CHAMBER);
    CHECK_FALSE(named("TEMPERATURE_WAIT SENSOR=\"temperature_sensor chamber\" MINIMUM=40"));
    CHECK_FALSE(named("TEMPERATURE_WAIT SENSOR=\"temperature_probe beacon_coil\" MINIMUM=40"));
    CHECK_FALSE(named("G4 P1000"));
    CHECK_FALSE(PrintStartCollector::heater_waited_on(
        classify_wait_line("TEMPERATURE_WAIT SENSOR=\"heater_generic dragonbreath\" MINIMUM=35"),
        ""));
}

TEST_CASE_METHOD(SnapmakerHeaterWaitFixture,
                 "the chamber device's own wait labels the chamber and ends with it",
                 "[print][collector][heater_wait][chamber_wait]") {
    use_appliance_chamber();
    set_chamber(280, 0);
    set_all_temps(/*bed*/ 1000, 1000, /*ext*/ 2100, 2100);
    state().temperature_state().update_from_status(
        {{"dragonbreath", {{"wait_active", true}, {"wait_target", 60.0}}}});
    report_for(2);
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
    CHECK(get_current_message() == "Waiting for chamber 28 / 60°C");
    CHECK(chamber_wait_flag() == 1);

    // The wait ends (the chamber got hot, or the target was cleared) while
    // the next wait goes on reporting: the chamber is no longer why.
    state().temperature_state().update_from_status(
        {{"dragonbreath", {{"wait_active", false}, {"wait_target", nullptr}}}});
    report_for(1);
    CHECK(chamber_wait_flag() == 0);
}

TEST_CASE_METHOD(SnapmakerHeaterWaitFixture,
                 "Snapmaker U1: a long chamber wait holds the pre-print past its deadline",
                 "[print][collector][snapmaker][heater_wait]") {
    set_all_temps(/*bed*/ 1000, 1000, /*ext*/ 2100, 2100);
    set_chamber(300, 600);
    for (int t = 1; t <= 900; ++t) {
        clock_.advance(std::chrono::seconds(1));
        feed_gcode("B:100.0 /100.0 T0:210.0 /210.0");
        if (t % 5 == 0) {
            tick();
        }
    }
    INFO("phase=" << static_cast<int>(get_current_phase()));
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_CHAMBER);
}

namespace {
class ArtilleryHeaterWaitFixture : public PrintStartCollectorHeaterFixture {
  public:
    ArtilleryHeaterWaitFixture() {
        collector().set_profile(PrintStartProfile::load("artillery_m1"));
        collector().start();
        drain_async_updates();
        collector().enable_fallbacks();
    }

    void feed(const std::string& line) {
        send_gcode_response(line);
        drain_async_updates();
    }

    void tick() {
        tick_fallbacks();
    }

    int progress() {
        return lv_subject_get_int(state().print_state().get_print_start_progress_subject());
    }

    helix::sim::SimulatedClock::ManualScope clock_{helix::sim::SimSpeed::of(1.0)};
};
} // namespace

TEST_CASE_METHOD(ArtilleryHeaterWaitFixture,
                 "A heater wait gives a sequential profile's phase, message and progress back",
                 "[print][collector][heater_wait]") {
    feed("[AM1P] State: HOMING_PREPRINT");
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    const std::string announced = get_current_message();
    REQUIRE(progress() == 62);

    set_all_temps(/*bed*/ 450, 1000, /*ext*/ 2100, 2100);
    feed("B:45.0 /100.0 T0:210.0 /210.0");
    tick();
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);
    REQUIRE(progress() == 62);

    clock_.advance(std::chrono::seconds(5));
    tick();
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    REQUIRE(get_current_message() == announced);
    REQUIRE(progress() == 62);
}

TEST_CASE_METHOD(ArtilleryHeaterWaitFixture,
                 "A phase signal right after a wait's last report keeps its phase",
                 "[print][collector][heater_wait]") {
    feed("[AM1P] State: NOZZLE_CLEAN");
    set_all_temps(/*bed*/ 450, 1000, /*ext*/ 2100, 2100);
    feed("B:45.0 /100.0 T0:210.0 /210.0");
    clock_.advance(std::chrono::milliseconds(500));
    feed("[AM1P] State: HOMING_PREPRINT");
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);

    // The first tick lands while the last report is still recent.
    clock_.advance(std::chrono::milliseconds(500));
    tick();
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    for (int i = 0; i < 4; ++i) {
        clock_.advance(std::chrono::seconds(5));
        tick();
        REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    }
    REQUIRE(progress() == 62);
}

namespace {

/// Replays a U1 console capture ("HH:MM:SS.mmm line") at its real timestamps,
/// with the fallback tick on the ETA timer's 5 s cadence. Heater state comes
/// from the wait reports themselves (bed and the active tool T2), seeded with
/// the given values until the first report.
///
/// serve() puts the printed file behind a ranged-read transfers API, and
/// position_at() scripts virtual_sdcard.file_position: from a time on, the
/// print stands at that byte.
class SnapmakerReplayFixture : public SnapmakerCollectorFixture {
  public:
    struct Shown {
        int ms; ///< since the first line
        PrintStartPhase phase;
        std::string message;
        int probes;
    };

    void serve(const std::string& filename, std::string bytes) {
        print_.emplace(client(), state(), filename);
        print_->transfers.put(filename, std::move(bytes));
    }

    ServedPrint& served() {
        REQUIRE(print_);
        return *print_;
    }
    void position_at(int ms, uint64_t pos) {
        positions_.push_back({ms, pos});
    }
    /// Also deliver each position as a subscribed virtual_sdcard.file_position
    /// frame, from a track of "seconds byte" lines the way a 1 Hz poll saw them.
    void stream_positions(const std::string& track) {
        std::ifstream f(collector_fixture_dir() + track);
        REQUIRE(f.is_open());
        double sec = 0.0;
        uint64_t pos = 0;
        while (f >> sec >> pos) {
            position_at(static_cast<int>(std::lround(sec * 1000)), pos);
        }
        REQUIRE(positions_.size() > 10);
        stream_positions_ = true;
    }

    /// @p tool is the active extruder's id in the wait reports ("T2").
    std::vector<Shown> replay(const std::string& file, int bed, int bed_target, int ext,
                              int ext_target, const std::string& tool = "T2") {
        const std::string path = collector_fixture_dir() + file;
        std::ifstream f(path);
        INFO("fixture: " << path);
        REQUIRE(f.is_open());

        struct Line {
            int ms;
            std::string text;
        };
        std::vector<Line> lines;
        for (std::string raw; std::getline(f, raw);) {
            int h = 0, m = 0;
            double sec = 0.0;
            REQUIRE(std::sscanf(raw.c_str(), "%d:%d:%lf", &h, &m, &sec) == 3);
            lines.push_back({static_cast<int>((h * 3600 + m * 60 + sec) * 1000), raw.substr(13)});
        }
        REQUIRE(lines.size() > 200);

        helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
        set_all_temps(bed, bed_target, ext, ext_target);
        collector().start();
        drain_async_updates();
        collector().enable_fallbacks();

        const int t0 = lines.front().ms;
        int now = t0;
        int next_tick = t0 + 5000;
        std::vector<Shown> shown;
        const auto note = [&]() {
            drain_async_updates();
            drain_async_updates();
            Shown cur{now - t0, get_current_phase(), get_current_message(),
                      PrintStartCollectorTestAccess::get_mesh_probe_current(collector())};
            if (shown.empty() || cur.phase != shown.back().phase ||
                cur.message != shown.back().message) {
                shown.push_back(std::move(cur));
            }
        };
        const auto tick = [&]() {
            collector().check_fallback_completion();
            note();
        };

        const std::regex reading(R"((\w+):(-?\d+\.\d) /(-?\d+\.\d))");
        size_t next_position = 0;
        // Each position from its own time on, up to @p at.
        const auto stand_at = [&](int at) {
            while (next_position < positions_.size() &&
                   positions_[next_position].first <= at - t0) {
                const int moved = t0 + positions_[next_position].first;
                if (moved > now) {
                    clock.advance(std::chrono::milliseconds(moved - now));
                    now = moved;
                }
                client().set_object_status("virtual_sdcard",
                                           {{"file_position", positions_[next_position].second}});
                if (stream_positions_) {
                    client().dispatch_status_update(
                        {{"virtual_sdcard",
                          {{"file_position", positions_[next_position].second}}}});
                    note();
                }
                ++next_position;
            }
        };
        for (const Line& line : lines) {
            while (next_tick <= line.ms) {
                stand_at(next_tick);
                clock.advance(std::chrono::milliseconds(next_tick - now));
                now = next_tick;
                tick();
                next_tick += 5000;
            }
            stand_at(line.ms);
            clock.advance(std::chrono::milliseconds(line.ms - now));
            now = line.ms;

            bool target_changed = false;
            for (std::sregex_iterator it(line.text.begin(), line.text.end(), reading), end;
                 it != end; ++it) {
                const std::string id = (*it)[1];
                const int temp = static_cast<int>(std::lround(std::stod((*it)[2]) * 10));
                const int target = static_cast<int>(std::lround(std::stod((*it)[3]) * 10));
                if (id == "B") {
                    target_changed |= target != bed_target;
                    bed = temp;
                    bed_target = target;
                } else if (id == tool) {
                    target_changed |= target != ext_target;
                    ext = temp;
                    ext_target = target;
                }
            }
            set_all_temps(bed, bed_target, ext, ext_target);
            feed_gcode(line.text);
            note();
            if (target_changed) {
                tick(); // the target observers run the fallback check
            }
        }
        return shown;
    }

    /// "seconds:PHASE" for each phase change, the way a reader scans the bar.
    static std::string phase_trace(const std::vector<Shown>& shown) {
        std::string trace;
        PrintStartPhase last = PrintStartPhase::IDLE;
        for (const Shown& s : shown) {
            if (s.phase == last) {
                continue;
            }
            last = s.phase;
            if (!trace.empty()) {
                trace += ' ';
            }
            trace +=
                std::to_string(s.ms / 1000) + ":" + std::string(print_start_phase_name(s.phase));
        }
        return trace;
    }

    static std::string full_trace(const std::vector<Shown>& shown) {
        std::string trace;
        char buf[160];
        for (const Shown& s : shown) {
            const std::string_view name = print_start_phase_name(s.phase);
            std::snprintf(buf, sizeof(buf), "%.1f %.*s \"%s\" n=%d\n", s.ms / 1000.0,
                          static_cast<int>(name.size()), name.data(), s.message.c_str(), s.probes);
            trace += buf;
        }
        return trace;
    }

  private:
    std::optional<ServedPrint> print_;
    std::vector<std::pair<int, uint64_t>> positions_;
    bool stream_positions_ = false;
};
} // namespace

// Snapmaker U1 replay with the print position: a one-head print's console from
// file open to its first layer (tests/fixtures/u1_bmcu_console.txt, 2026-10-17),
// virtual_sdcard.file_position as a 1 Hz poll saw it (u1_bmcu_positions.txt,
// "seconds byte"), and the file's start block at its real offsets
// (u1_bmcu_start.gcode, from byte 12744). The head reports as T1. The
// firmware's print_task_config skipped BED_MESH_CALIBRATE ("does not do
// auto-leveling"), so the position jumps from G28 Z straight to M109 S260.

namespace {
std::string u1_bmcu_file() {
    std::ifstream f(collector_fixture_dir() + "u1_bmcu_start.gcode", std::ios::binary);
    REQUIRE(f.is_open());
    std::string block((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return std::string(12744, '\n') + block;
}
} // namespace

TEST_CASE_METHOD(SnapmakerReplayFixture,
                 "Snapmaker U1: the print position shows the cleans, Z probes and prime line",
                 "[print][collector][snapmaker][start_block][integration]") {
    serve("u1_bmcu.gcode", u1_bmcu_file());
    stream_positions("u1_bmcu_positions.txt");
    const auto shown = replay("u1_bmcu_console.txt", /*bed*/ 230, 0, /*ext*/ 250, 0, "T1");
    CAPTURE(full_trace(shown));

    // The firmware's action codes name the bed inspect, the extruder check,
    // the feed and the plate detect; the heater waits name their heater. The
    // position adds the rest: G28 X Y, each clean, each G28 Z and the prime
    // line, each from the moment the print reaches its line. The skipped mesh
    // never shows.
    REQUIRE(phase_trace(shown) ==
            "0:INITIALIZING 0:HOMING 26:BED_MESH 87:INITIALIZING 94:HEATING_NOZZLE "
            "115:INITIALIZING 145:HEATING_NOZZLE 186:CLEANING 190:HOMING 210:BED_MESH "
            "224:HEATING_NOZZLE 234:CLEANING 249:HEATING_NOZZLE 270:HEATING_BED 319:HOMING "
            "340:HEATING_NOZZLE 359:PURGING");
    const auto message_at = [&](int s) {
        const auto it = std::find_if(shown.begin(), shown.end(),
                                     [&](const Shown& x) { return x.ms / 1000 == s; });
        REQUIRE(it != shown.end());
        return it->message;
    };
    CHECK(message_at(0) == "Preparing Print...");
    CHECK(shown[1].message == "Homing axes...");
    CHECK(message_at(190) == "Probing Z...");
    CHECK(message_at(319) == "Probing Z...");
    CHECK(message_at(186) == "Cleaning Nozzle...");
    CHECK(message_at(359) == "Purging...");
    for (const Shown& s : shown) {
        CHECK(s.message != "Bed mesh...");
    }
    // One head read; every other ranged read is a wait line's.
    const auto& reads = served().transfers.range_requests;
    CHECK(std::count(reads.begin(), reads.end(),
                     std::pair<uint64_t, size_t>{0, helix::kStartBlockHeadBytes}) == 1);

    // Each phase's history entry is the time it showed, over every visit:
    // HOMING three times, CLEANING and BED_MESH twice.
    collector().complete_from_external_signal("first layer");
    drain_async_updates();
    const int end_ms = shown.back().ms + 17400; // the last line, 377.3 s
    std::map<int, int> shown_ms;
    for (size_t i = 0; i < shown.size(); ++i) {
        const int until = i + 1 < shown.size() ? shown[i + 1].ms : end_ms;
        shown_ms[static_cast<int>(shown[i].phase)] += until - shown[i].ms;
    }
    const auto entries = collector().predictor().get_entries();
    REQUIRE_FALSE(entries.empty());
    const auto& durations = entries.back().phase_durations;
    CAPTURE(durations.size());
    for (const PrintStartPhase phase : {PrintStartPhase::HOMING, PrintStartPhase::BED_MESH,
                                        PrintStartPhase::CLEANING, PrintStartPhase::PURGING}) {
        const int p = static_cast<int>(phase);
        CAPTURE(print_start_phase_name(phase));
        REQUIRE(durations.count(p) == 1);
        CHECK(durations.at(p) == Catch::Approx(shown_ms[p] / 1000).margin(1));
    }
    CHECK(durations.count(static_cast<int>(PrintStartPhase::CLEANING)) == 1);
    CHECK(durations.at(static_cast<int>(PrintStartPhase::CLEANING)) < 25);
    // Nothing showed SOAKING, and INITIALIZING and the heating phases are not
    // recorded as phases.
    CHECK(durations.count(static_cast<int>(PrintStartPhase::SOAKING)) == 0);
    CHECK(durations.count(static_cast<int>(PrintStartPhase::INITIALIZING)) == 0);
    CHECK(durations.count(static_cast<int>(PrintStartPhase::HEATING_BED)) == 0);
}

TEST_CASE_METHOD(SnapmakerReplayFixture,
                 "Snapmaker U1: a firmware code on a step's line is not overwritten by the step",
                 "[print][collector][snapmaker][start_block]") {
    // BED_MESH_CALIBRATE announces its 60 s soak first thing, and its status
    // frame, batched, arrives after that console line.
    std::string file = u1_bmcu_file();
    serve("u1_bmcu.gcode", file);
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
    collector().start();
    drain_async_updates();
    const auto at = [&](uint64_t pos) {
        client().dispatch_status_update({{"virtual_sdcard", {{"file_position", pos}}}});
        drain_async_updates();
        drain_async_updates();
    };
    at(14316); // G28 Z: the first position reads the head
    at(14316);
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    REQUIRE(get_current_message() == "Probing Z...");

    clock.advance(std::chrono::seconds(20));
    feed_gcode("// Success: Set action code BED_PREHEATING");
    REQUIRE(get_current_phase() == PrintStartPhase::SOAKING);
    clock.advance(std::chrono::milliseconds(250));
    at(14559);
    CHECK(get_current_phase() == PrintStartPhase::SOAKING);
    // The mesh command prints that code itself, so the step is not held for
    // later either.
    clock.advance(std::chrono::seconds(2));
    at(14559);
    CHECK(get_current_message() == "Heat Soaking...");

    // A step with no console line ahead of it shows.
    clock.advance(std::chrono::seconds(60));
    at(14840);
    CHECK(get_current_phase() == PrintStartPhase::PURGING);
}

TEST_CASE_METHOD(SnapmakerReplayFixture,
                 "Snapmaker U1: stopping the collector cancels the head read in flight",
                 "[print][collector][snapmaker][start_block]") {
    serve("u1_bmcu.gcode", u1_bmcu_file());
    served().transfers.hold_from = 1;
    collector().start();
    drain_async_updates();
    client().dispatch_status_update({{"virtual_sdcard", {{"file_position", 14002}}}});
    drain_async_updates();
    REQUIRE(served().transfers.ranges == 1);
    REQUIRE(served().transfers.last_cancel);
    CHECK_FALSE(served().transfers.last_cancel->load());

    collector().stop();
    CHECK(served().transfers.last_cancel->load());
    served().transfers.release_held();
    drain_async_updates();
}

namespace {
/// A started U1 collector serving the BMCU file, with position frames.
class SnapmakerStartBlockFixture : public SnapmakerReplayFixture {
  public:
    SnapmakerStartBlockFixture() {
        serve("u1_bmcu.gcode", u1_bmcu_file());
        collector().start();
        drain_async_updates();
    }
    void at(uint64_t pos) {
        client().dispatch_status_update({{"virtual_sdcard", {{"file_position", pos}}}});
        drain_async_updates();
        drain_async_updates();
    }
    helix::sim::SimulatedClock::ManualScope clock{helix::sim::SimSpeed::of(1.0)};
};
} // namespace

TEST_CASE_METHOD(SnapmakerStartBlockFixture,
                 "Snapmaker U1: a step after the previous command's last code shows once the "
                 "grace passes",
                 "[print][collector][snapmaker][start_block]") {
    at(13824); // G28 Z I140 J140: the first position reads the head
    at(13824);
    REQUIRE(get_current_message() == "Probing Z...");

    clock.advance(std::chrono::seconds(10));
    feed_gcode("// Success: Set action code DETECT_PLATE");
    REQUIRE(get_current_message() == "Detecting plate...");
    // The position passes ROUGHLY_CLEAN_NOZZLE: no command of the block prints
    // DETECT_PLATE for a clean, so the code was the plate detect's last word.
    const auto pass_the_clean = [&] {
        clock.advance(std::chrono::milliseconds(300));
        at(14023);
    };

    SECTION("a repeated code that changes nothing does not hold it") {
        clock.advance(std::chrono::seconds(5));
        feed_gcode("// Success: Set action code DETECT_PLATE");
        pass_the_clean();
        CHECK(get_current_phase() == PrintStartPhase::CLEANING);
    }
    SECTION("it shows once the grace passes") {
        pass_the_clean();
        CHECK(get_current_message() == "Detecting plate...");
        clock.advance(std::chrono::seconds(1));
        at(14023);
        CHECK(get_current_phase() == PrintStartPhase::CLEANING);
    }
    SECTION("a console change after it cancels it") {
        pass_the_clean();
        clock.advance(std::chrono::milliseconds(300));
        feed_gcode("// Success: Set action code PRINT_SWITCH_CHECKING");
        REQUIRE(get_current_message() == "Checking extruders...");
        clock.advance(std::chrono::seconds(2));
        at(14023);
        CHECK(get_current_message() == "Checking extruders...");
    }
}

TEST_CASE_METHOD(SnapmakerStartBlockFixture,
                 "Snapmaker U1: a held step shows at the ETA tick when no position follows",
                 "[print][collector][snapmaker][start_block]") {
    at(13824);
    at(13824);
    clock.advance(std::chrono::seconds(10));
    feed_gcode("// Success: Set action code DETECT_PLATE");
    clock.advance(std::chrono::milliseconds(300));
    at(14023); // past ROUGHLY_CLEAN_NOZZLE: held behind the plate detect's code
    REQUIRE(get_current_message() == "Detecting plate...");

    // The clean's moves keep the position on its line: no frame comes, and
    // only the collector's periodic timer is left to show the step.
    clock.advance(std::chrono::seconds(1));
    PrintStartCollectorTestAccess::fire_eta_timer(collector());
    drain_async_updates();
    drain_async_updates();
    CHECK(get_current_phase() == PrintStartPhase::CLEANING);
}

TEST_CASE_METHOD(SnapmakerStartBlockFixture,
                 "Snapmaker U1: a heater wait reads its line at the subscribed position",
                 "[print][collector][snapmaker][start_block][wait_line]") {
    collector().enable_fallbacks();
    at(14271); // M109 S170, a cool-down; no virtual_sdcard query is answered
    at(14271);
    set_all_temps(/*bed*/ 870, 1000, /*ext*/ 1900, 1700);
    feed_gcode("B:87.0 /100.0 T1:190.0 /170.0");
    for (int i = 0; i < 2; ++i) {
        tick_fallbacks();
    }
    // The nozzle above its target reads as arrived, so a guess says the bed.
    CHECK(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
}

TEST_CASE_METHOD(SnapmakerReplayFixture,
                 "Snapmaker U1: a head read answered after a new start shows nothing",
                 "[print][collector][snapmaker][start_block]") {
    serve("u1_bmcu.gcode", u1_bmcu_file());
    served().transfers.hold_from = 1;
    collector().start();
    drain_async_updates();
    client().dispatch_status_update({{"virtual_sdcard", {{"file_position", 14023}}}});
    drain_async_updates();
    REQUIRE(served().transfers.ranges == 1);

    // The next print's file has no steps; its frames name it.
    collector().stop();
    served().transfers.put("other.gcode", std::string(14100, '\n') + "M104 S0\n");
    collector().start();
    drain_async_updates();
    client().dispatch_status_update({{"print_stats", {{"filename", "other.gcode"}}},
                                     {"virtual_sdcard", {{"file_position", 14023}}}});
    drain_async_updates();
    REQUIRE(served().transfers.ranges == 2);
    served().transfers.release_held();
    drain_async_updates();
    drain_async_updates();
    CHECK(get_current_phase() == PrintStartPhase::INITIALIZING);
}

// Snapmaker U1 replay: a 3-tool print's console from file open to the nozzle
// heating for the prime line (tests/fixtures/u1_tool_probe_clean_console.txt,
// 2026-10-16, t=0 at 21:48:13.136). Each G28 Z, after a tool pick or before the
// mesh, prints "// z offset:" and touches one point; the mesh is announced by
// BED_PREHEATING (a 60 s soak), BED_PRESCANNING (four corners) and
// BED_LEVELING (36 points). Which heater a wait shows is not asserted here.

TEST_CASE_METHOD(SnapmakerReplayFixture,
                 "Snapmaker U1: real tool Z touches and the announced mesh replay in order",
                 "[print][collector][snapmaker][integration]") {
    const auto shown =
        replay("u1_tool_probe_clean_console.txt", /*bed*/ 352, 1000, /*ext*/ 1567, 1700);
    CAPTURE(full_trace(shown));

    // The display change that starts within 1 ms of `ms`.
    const auto at = [&](int ms) -> const Shown& {
        const auto it = std::find_if(shown.begin(), shown.end(),
                                     [&](const Shown& s) { return std::abs(s.ms - ms) <= 1; });
        INFO("no display change at " << ms << " ms");
        REQUIRE(it != shown.end());
        return *it;
    };
    const auto shows = [&](int ms, PrintStartPhase phase, const char* message) {
        const Shown& s = at(ms);
        CAPTURE(ms, s.message);
        REQUIRE(s.phase == phase);
        REQUIRE(s.message == message);
    };

    shows(26516, PrintStartPhase::BED_MESH, "Inspecting bed...");
    shows(36155, PrintStartPhase::INITIALIZING, "Checking extruders...");

    // The tool picked by the switch check touches the bed centre.
    shows(55829, PrintStartPhase::HOMING, "Probing Z...");
    for (const Shown& s : shown) {
        if (s.ms > 55829 && s.ms < 69787) {
            CAPTURE(s.ms, s.message);
            REQUIRE(s.phase != PrintStartPhase::BED_MESH);
        }
    }
    shows(69787, PrintStartPhase::BED_MESH, "Detecting plate...");

    // G28 Z before the mesh, then the announced mesh steps.
    shows(324904, PrintStartPhase::HOMING, "Probing Z...");
    shows(339703, PrintStartPhase::SOAKING, "Heat Soaking...");
    shows(399740, PrintStartPhase::BED_MESH, "Validating bed mesh...");

    // BED_LEVELING restarts the count, and its G28 Z 1 ms later moves nothing.
    shows(433454, PrintStartPhase::BED_MESH, "Bed mesh...");
    const auto leveling = std::find_if(shown.begin(), shown.end(),
                                       [](const Shown& s) { return s.message == "Bed mesh..."; });
    REQUIRE(std::prev(leveling)->message == "Validating bed mesh (4)");
    REQUIRE(leveling->probes == 0);
    REQUIRE(std::next(leveling)->message == "Bed mesh (1)");
    for (auto it = leveling; it != shown.end(); ++it) {
        REQUIRE(it->phase != PrintStartPhase::HOMING);
    }

    // 36 mesh points, none of the corners.
    const auto last_mesh = std::find_if(shown.rbegin(), shown.rend(), [](const Shown& s) {
        return s.phase == PrintStartPhase::BED_MESH;
    });
    REQUIRE(last_mesh->message == "Bed mesh (36)");

    // The nozzle heats for the prime line once the mesh ends.
    REQUIRE(shown.back().phase == PrintStartPhase::HEATING_NOZZLE);
    REQUIRE(shown.back().ms >= 529565);
    REQUIRE(shown.back().ms <= 530000);
}

// Stock Klipper adaptive bed_mesh — "Adapted probe count: N,M" populates the
// live denominator via the generic gcode_response parser (no profile-side
// schema needed). Uses the default profile to verify the path works for
// Voron / KAMP / generic Klipper setups that emit this line.

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Adapted probe count outranks the configured grid when it precedes the mesh",
                 "[print][collector][bed_mesh][adapted]") {
    // Klipper prints the adapted grid inside BED_MESH_CALIBRATE, which can be
    // before the collector enters BED_MESH; entry then asks Moonraker for the
    // configured 6x6 grid.
    client().set_config_bed_mesh_probe_count(6, 6);
    client().gcode_script("BED_MESH_CLEAR");
    collector().start();
    drain_async_updates();

    SECTION("Without an adapted line the configured grid is the total") {
        enter_mesh_via_markers(*this);
        drain_async_updates();
        drain_async_updates();
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
        CHECK(PrintStartCollectorTestAccess::get_mesh_probe_total(collector()) == 36);
    }

    SECTION("The adapted grid survives mesh entry and the configfile answer") {
        send_gcode_response("G28");
        send_gcode_response("// Adapted probe count: (5,5)");
        send_gcode_response("BED_MESH_CALIBRATE");
        drain_async_updates();
        drain_async_updates();
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
        CHECK(PrintStartCollectorTestAccess::get_mesh_probe_total(collector()) == 25);

        send_gcode_response("// probe at 10.000,10.000 is z=0.100000");
        drain_async_updates();
        CHECK(get_current_message().find("(1/25)") != std::string::npos);
    }
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Klipper's adaptive mesh lines start the bed mesh on the default profile",
                 "[print][collector][bed_mesh][adapted]") {
    // Klipper echoes nothing a macro runs, so a PRINT_START's
    // BED_MESH_CALIBRATE ADAPTIVE=1 reaches the console only as the lines
    // bed_mesh.py prints for the adapted grid.
    collector().start();
    drain_async_updates();
    send_gcode_response("G28");
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);

    SECTION("bounds, then the probe count") {
        send_gcode_response("// Adapted mesh bounds: ([30.0, 30.0],[270.0, 270.0])");
        drain_async_updates();
        CHECK(get_current_phase() == PrintStartPhase::BED_MESH);
        send_gcode_response("// Adapted probe count: (7,7)");
        drain_async_updates();
    }

    SECTION("the probe count alone") {
        send_gcode_response("// Adapted probe count: (7,7)");
        drain_async_updates();
    }

    SECTION("a count without brackets") {
        send_gcode_response("// Adapted probe count: 7,7");
        drain_async_updates();
    }

    CHECK(get_current_phase() == PrintStartPhase::BED_MESH);
    send_gcode_response("// probe at 30.000,30.000 is z=0.100000");
    drain_async_updates();
    CHECK(get_current_message().find("(1/49)") != std::string::npos);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture, "PrintStartCollector - layer advance latch",
                 "[print_start][regression]") {
    // The pre-print phase can only end once layer data is proven to belong to
    // THIS print. A zero sample proves it, but is not guaranteed to arrive —
    // notify_status_update is coalesced. The advance latch is the second route;
    // it must not fire on a stale positive carried over from a previous print,
    // which is static by definition.
    SECTION("repeated stale value never arms the latch") {
        for (int i = 0; i < 5; ++i) {
            collector().note_current_layer(97);
        }
        CHECK_FALSE(collector().has_seen_layer_advance());
        CHECK_FALSE(collector().has_seen_layer_zero());
    }
    SECTION("an increase arms it") {
        collector().note_current_layer(3);
        CHECK_FALSE(collector().has_seen_layer_advance());
        collector().note_current_layer(8);
        CHECK(collector().has_seen_layer_advance());
    }
    SECTION("a zero sample arms the original latch") {
        collector().note_current_layer(0);
        CHECK(collector().has_seen_layer_zero());
    }
}

// K1C replay: probe lines are mesh data, not phase patterns

/**
 * @brief Replay a real K1C PRINT_START through the collector
 *
 * Verbatim from klippy.log of the 2026-08-19 print Bed_Mesh_Test_Layer_PLA,
 * in the order Moonraker forwarded it. The K1 firmware's interesting phases
 * (PRTouch homing, accurate G28, the CHECK_BED_MESH corner validation) echo
 * nothing to gcode_response, so the stream is sparse: two nozzle-wipe
 * markers, a long silent gap, then one "probe at" line per mesh point, then
 * the draw-line heater markers. The pre-mesh buffer's 5-distinct-point
 * threshold is what carries the collector from CLEANING into BED_MESH.
 */
class K1CPrintStartReplayFixture : public PrintStartCollectorHeaterFixture {
  public:
    K1CPrintStartReplayFixture() {
        auto profile = PrintStartProfile::load("creality_k1");
        REQUIRE(profile != nullptr);
        REQUIRE(profile->name().find("K1") != std::string::npos);
        collector().set_profile(std::move(profile));
        // configfile.settings.bed_mesh.probe_count = 5x5 — what the real
        // printer answered to the entry-time objects.query (the live mesh is
        // cleared at print start, so probe_count is the source, not
        // probed_matrix).
        client().set_config_bed_mesh_probe_count(5, 5);
        // The mock starts with a probed mesh and answers the query with it.
        client().gcode_script("BED_MESH_CLEAR");
    }

    void settle() {
        drain_async_updates();
        drain_async_updates();
    }

    /// One K1C probe line — a single sample per point, no z_compensation twin.
    void point(double x, double y) {
        char buf[120];
        std::snprintf(buf, sizeof(buf), "// probe at %.3f,%.3f is z=0.160594", x, y);
        send_gcode_response(buf);
    }
};

/**
 * The K1C's longest display dead-zone is the stretch between the nozzle-wipe
 * markers and the first mesh probe line: accurate Z homing and the bed-mesh
 * corner validation run there, and the firmware echoes none of it to
 * gcode_response (2026-08-19, ~3 minutes stuck on "Cleaning Nozzle...").
 *
 * What the printer DOES emit is a bed_mesh status flap: klippy reports the
 * loaded profile, then clears it, when the probing sequence begins. A mesh
 * that disappears while the collector is in CLEANING is the start of that
 * silent meshing work, so the display moves to "Bed Meshing..." — with the
 * probe denominator already sized from the entry-time query. The same clear
 * arriving BEFORE the nozzle clean is the rough G28's own mesh clear and
 * carries no phase information.
 */
TEST_CASE_METHOD(K1CPrintStartReplayFixture,
                 "PrintStartCollector: bed-mesh clear during cleaning enters Bed Meshing",
                 "[print][collector][k1c][bedmesh-flap]") {
    collector().start();
    settle();
    collector().enable_fallbacks();

    send_gcode_response("// not prepare.");
    settle();
    REQUIRE(get_current_phase() == PrintStartPhase::INITIALIZING);

    // Rough G28: mesh reported, then cleared — before any clean marker, so
    // it must not move the phase.
    collector().note_bed_mesh_presence(true);
    collector().note_bed_mesh_presence(false);
    settle();
    REQUIRE(get_current_phase() == PrintStartPhase::INITIALIZING);

    // Nozzle wipe markers put the display in CLEANING.
    send_gcode_response("// [CLEAR_NOZZLE_QUICK] src_pos[2]:3.213906");
    settle();
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);

    // Mesh re-reported mid-sequence: presence alone changes nothing.
    collector().note_bed_mesh_presence(true);
    settle();
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);

    // Accurate G28 clears it — leveling work begins, display follows.
    collector().note_bed_mesh_presence(false);
    settle();
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    REQUIRE(get_current_message() == "Bed Meshing...");

    // Mesh probes now count against the denominator the entry query fetched.
    const double c[] = {5.0, 57.5, 110.0, 162.5, 215.0};
    for (double x : c) {
        point(x, 5.0);
    }
    settle();
    REQUIRE(PrintStartCollectorTestAccess::get_mesh_probe_total(collector()) == 25);
    REQUIRE(get_current_message() == "Bed Meshing (5/25)");
}

/**
 * Profile "message" strings are English tags like every other translatable
 * string, but they reach the display raw from the profile JSON — a German
 * user saw "Cleaning Nozzle..." straight through the whole pre-print. They
 * now pass through lv_tr() at match time, so the tag resolves through the
 * loaded pack like the built-in labels do.
 */

// Timeout must key on quiet, not on elapsed time

/**
 * On any printer that meshes after heating, the heaters sit at target minutes
 * before the pre-print is over. A timeout there ends Preparing mid-sequence
 * and saves no phase timings, so the prediction that set the deadline cannot
 * grow: a K2 Plus predicted at 185s runs ~1140s.
 *
 * A printer still narrating its pre-print is not stuck, however long it takes.
 */

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A heater sampled during the last print is not climbing on the next",
                 "[print][collector][timeout]") {
    // The last print's final fallback sample caught the bed mid-climb.
    collector().start();
    drain_async_updates();
    reset_collector_to_idle();
    collector().enable_fallbacks();
    set_all_temps(500, 1050, 2650, 2650);
    tick_fallbacks();
    REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);
    collector().stop();
    drain_async_updates();

    // The next print starts with the bed hot, just short of its target, and quiet.
    collector().start();
    drain_async_updates();
    reset_collector_to_idle();
    collector().enable_fallbacks();
    PrintStartCollectorTestAccess::set_predicted_total(collector(), 0.0f);
    set_all_temps(1040, 1050, 2650, 2650);
    PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 400);

    tick_fallbacks();

    // Nothing climbed since this print began, so the quiet timeout ends it.
    REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
}

// POSITION TELEMETRY INTEGRATION — silent-window refinement, end to end.
// Coordinates below are the real K1C capture values (mesh 5..215, wipe strip
// beyond Y=215, centre probes at ~(110,110), corner validation at the mesh
// corners, sweep rows marching X at constant Y).

TEST_CASE_METHOD(K1CPrintStartReplayFixture,
                 "Position samples refine the silent window's status line",
                 "[print][collector][k1c][position]") {
    collector().start();
    settle();
    collector().enable_fallbacks();
    collector().note_mesh_bounds(5.0f, 215.0f, 5.0f, 215.0f);

    // The console marker that enters CLEANING — then the firmware goes quiet
    // (no forwarded markers for the Z probes / corner validation / sweep).
    send_gcode_response("// [CLEAR_NOZZLE_QUICK] src_pos[2]:3.1676562");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);

    // Centre Z probes: hover-and-dip at the mesh centre.
    collector().note_position_sample(114.1f, 103.7f, 6.0f);
    collector().note_position_sample(114.1f, 103.7f, 0.0f);
    collector().note_position_sample(110.7f, 110.9f, 6.0f);
    collector().note_position_sample(110.7f, 110.9f, 0.0f);
    drain_async_updates();
    REQUIRE(get_current_message() == "Probing Z...");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING); // message-only

    // Corner validation tour: three distinct mesh corners.
    collector().note_position_sample(5.0f, 5.0f, 5.0f);
    collector().note_position_sample(5.0f, 215.0f, 5.0f);
    collector().note_position_sample(215.0f, 215.0f, 5.0f);
    drain_async_updates();
    REQUIRE(get_current_message() == "Checking Bed Mesh...");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);

    // Sweep march promotes the phase (same edge the bed-mesh flap produces).
    collector().note_position_sample(57.5f, 5.0f, 3.0f);
    collector().note_position_sample(110.0f, 5.0f, 3.0f);
    collector().note_position_sample(162.5f, 5.0f, 3.0f);
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    REQUIRE(get_current_message() == "Bed Meshing...");
}

TEST_CASE_METHOD(K1CPrintStartReplayFixture,
                 "Buffered pre-mesh probes are credited when the sweep march promotes BED_MESH",
                 "[print][collector][k1c][position]") {
    // K1C: the two front-row probes arrive before the position classifier's
    // sweep-march verdict and are buffered ("Pre-mesh probe point 1/5
    // (buffering)"). Promoting to BED_MESH must count them, or the displayed
    // count lags the physical taps by 2 for the whole mesh.
    collector().start();
    settle();
    collector().enable_fallbacks();
    collector().note_mesh_bounds(5.0f, 215.0f, 5.0f, 215.0f);
    send_gcode_response("// [CLEAR_NOZZLE_QUICK] src_pos[2]:3.1676562");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);

    // Two front-row probe lines buffer below the console entry threshold.
    point(110.0, 5.0);
    point(130.0, 5.0);
    settle();
    REQUIRE(PrintStartCollectorTestAccess::get_mesh_probe_current(collector()) == 0);

    // The sweep march promotes BED_MESH from position telemetry.
    collector().note_position_sample(110.0f, 5.0f, 3.0f);
    collector().note_position_sample(130.0f, 5.0f, 3.0f);
    collector().note_position_sample(150.0f, 5.0f, 3.0f);
    collector().note_position_sample(170.0f, 5.0f, 3.0f);
    drain_async_updates();

    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    // The buffered front row is the sweep's first points.
    REQUIRE(PrintStartCollectorTestAccess::get_mesh_probe_current(collector()) == 2);
}

// PHASE-OBJECT STATUS SOURCE TESTS
//
// A profile may declare a status object whose field carries structured phase
// state. Those frames arrive on notify_status_update (not gcode_response) and
// feed the same match/apply pipeline a console line takes, so weights and
// progress behave identically. Console matching is untouched - both feeds
// coexist and weights arbitrate.

TEST_CASE_METHOD(PrintStartCollectorSequentialFixture,
                 "Unchanged phase-object state does not re-fire",
                 "[print][collector][phase_object]") {
    collector().start();
    drain_async_updates();

    send_status_update({{"operation_context", {{"current_state", "MESHING"}}}});
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    REQUIRE(get_current_message() == "Bed Mesh...");

    // A console signal relabels the same phase - a real sub-phase change that
    // the status feed must not clobber when the object re-delivers its
    // unchanged state (Klipper notifies on every field change in the object).
    send_gcode_response("// State: KAMP LEVELING...");
    REQUIRE(get_current_message() == "Creating bed mesh...");

    send_status_update({{"operation_context", {{"current_state", "MESHING"}}}});
    REQUIRE(get_current_message() == "Creating bed mesh...");

    // A NEW state still applies after the suppressed repeat.
    send_status_update({{"operation_context", {{"current_state", "PRINTING"}}}});
    REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
    REQUIRE(get_current_progress() == 100);
}

// CONTEXT-QUALIFIED PHASE OBJECT
//
// Forge-X publishes operation_context: a stack of nested steps (context_types,
// outermost first) and current_state, the innermost step's state. One state
// string means different things in different steps, so the profile matches
// "<innermost type>/<state>". Moonraker sends only the fields that changed.

class ForgeXCollectorFixture : public PrintStartCollectorHeaterFixture {
  public:
    ForgeXCollectorFixture() {
        auto profile = PrintStartProfile::load("forge_x");
        REQUIRE(profile->name() == "Forge-X Mod");
        collector().set_profile(std::move(profile));
    }

    /// One operation_context delta frame through notify_status_update.
    void context(const json& fields) {
        client().dispatch_status_update({{"operation_context", fields}});
        drain_async_updates();
    }
};

TEST_CASE_METHOD(ForgeXCollectorFixture,
                 "A context opened before the collector armed qualifies its states",
                 "[print][collector][phase_object][forge_x]") {
    // The print context begins in the same breath as print_stats goes to
    // printing, so its frame can pass before start(), and with no nested
    // step it never changes again.
    client().set_object_status("operation_context",
                               {{"context_types", {"print"}}, {"current_state", "CHECKING FILE"}});
    collector().start();
    drain_async_updates();
    REQUIRE(get_current_message() == "Verifying file...");

    context({{"current_state", "PRIMING"}});
    REQUIRE(get_current_phase() == PrintStartPhase::PURGING);
}

TEST_CASE_METHOD(ForgeXCollectorFixture,
                 "The start-up query fills only fields no frame has delivered",
                 "[print][collector][phase_object][forge_x]") {
    collector().start();
    drain_async_updates();

    context({{"context_types", {"print", "kamp"}}});
    // A late answer to the start-up query still says the print context; the
    // frame is newer and keeps kamp.
    PrintStartCollectorTestAccess::feed_phase_object_seed(
        collector(),
        {{"operation_context", {{"context_types", {"print"}}, {"current_state", "LEVELING"}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
}

TEST_CASE_METHOD(ForgeXCollectorFixture,
                 "A late start-up answer from an earlier run does not seed the next",
                 "[print][collector][phase_object][forge_x]") {
    const json answer = {
        {"result",
         {{"status",
           {{"operation_context",
             {{"context_types", {"print", "kamp"}}, {"current_state", "LEVELING"}}}}}}}};
    collector().start();
    drain_async_updates();
    const uint64_t first_run = PrintStartCollectorTestAccess::run_generation(collector());
    collector().stop();
    collector().start();
    drain_async_updates();

    PrintStartCollectorTestAccess::answer_phase_object_query(collector(), answer, first_run);
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::INITIALIZING);

    PrintStartCollectorTestAccess::answer_phase_object_query(
        collector(), answer, PrintStartCollectorTestAccess::run_generation(collector()));
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
}

TEST_CASE_METHOD(ForgeXCollectorFixture, "Bed mesh validation names no point count",
                 "[print][collector][phase_object][forge_x][mesh]") {
    // _CHECK_BED_MESH probes five points against the loaded 25-point mesh,
    // so a count would read "(5/25)" and end there.
    client().set_config_bed_mesh_probe_count(5, 5);
    collector().start();
    drain_async_updates();

    context({{"context_types", {"print", "mesh_validation"}}, {"current_state", "CHECKING MESH"}});
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    const double points[][2] = {{-110, 60}, {-110, -110}, {60, -110}, {110, -110}, {110, 60}};
    for (const auto& p : points) {
        for (int sample = 0; sample < 3; ++sample) {
            char line[96];
            std::snprintf(line, sizeof(line), "// probe at %.3f,%.3f is z=-2.100000", p[0], p[1]);
            send_gcode_response(line);
        }
    }
    drain_async_updates();
    CHECK(get_current_message() == "Validating bed mesh...");
    CHECK(PrintStartCollectorTestAccess::get_mesh_probe_total(collector()) == 0);
    CHECK(PrintStartCollectorTestAccess::get_mesh_probe_current(collector()) == 0);
}

TEST_CASE_METHOD(ForgeXCollectorFixture, "A live pre-print step holds the deadline timeouts",
                 "[print][collector][phase_object][forge_x][timeout]") {
    // Heaters at target, the printer silent past the quiet gate and the
    // deadline: everything a timeout waits for, except that the printer says
    // it is still cooling the nozzle inside the clean.
    set_all_temps(1050, 1050, 1200, 1200);
    collector().start();
    drain_async_updates();
    collector().enable_fallbacks();
    context({{"context_types", {"print", "kamp", "nozzle_clean"}},
             {"current_state", "COOLING NOZZLE"}});
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
    PrintStartCollectorTestAccess::set_predicted_total(collector(), 180.0f);

    SECTION("the adaptive and flat timeouts wait") {
        PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 600);
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
        PrintStartCollectorTestAccess::set_predicted_total(collector(), 0.0f);
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
    }

    SECTION("the ceiling still ends it") {
        PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 1850);
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
    }

    SECTION("a state that names no step does not release the hold") {
        context({{"context_types", {"print", "kamp"}}, {"current_state", nullptr}});
        PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 600);
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
    }

    SECTION("an empty context stack releases the hold") {
        // Every context ended (an error or a restart reset the stack): no
        // step is under way any more.
        context({{"context_types", json::array()}, {"current_state", nullptr}});
        REQUIRE_FALSE(collector().in_live_preprint_step());
        PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 600);
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
    }

    SECTION("the same step pushed again after the stack emptied holds again") {
        context({{"context_types", json::array()}, {"current_state", nullptr}});
        REQUIRE_FALSE(collector().in_live_preprint_step());
        context({{"context_types", {"print", "kamp", "nozzle_clean"}},
                 {"current_state", "COOLING NOZZLE"}});
        REQUIRE(collector().in_live_preprint_step());
        PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 600);
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
    }
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A bare phase-object state does not hold the timeouts",
                 "[print][collector][phase_object][timeout]") {
    // A state with no context is a label that may stay up long after its
    // step ended (display_status keeps the last SET_DISPLAY_TEXT), so it
    // leaves the timeouts as they were.
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"({"name":"bare","phase_object":{"object":"operation_context","field":"current_state"},)"
        R"("state_patterns":[{"pattern":"COOLING","phase":"CLEANING","message":"Cooling for probing..."}]})"));
    REQUIRE(profile != nullptr);
    collector().set_profile(std::move(profile));
    set_all_temps(1050, 1050, 1200, 1200);
    collector().start();
    drain_async_updates();
    collector().enable_fallbacks();
    client().dispatch_status_update({{"operation_context", {{"current_state", "COOLING"}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);

    PrintStartCollectorTestAccess::set_predicted_total(collector(), 180.0f);
    PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 600);
    tick_fallbacks();
    REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
}

// STATUS-SIGNAL RULE TESTS
//
// Profiles may declare physical phase-inference rules ("status_signals"):
// predicates over status objects, applied on the false->true rising edge only.
// Matches feed apply_profile_match(), so weights arbitrate against console
// narration exactly as they do for every other source.

TEST_CASE_METHOD(PrintStartCollectorSequentialFixture,
                 "at_cutter fires PURGING on the rising edge of both-negative position",
                 "[print][collector][status_signals]") {
    collector().start();
    drain_async_updates();

    // Mid-bed: neither rule holds, the latch stays disengaged.
    send_status_update({{"toolhead", {{"position", {114.0, 110.0, 10.0}}}}});
    REQUIRE(get_current_phase() == PrintStartPhase::INITIALIZING);

    // Both axes negative: the head is at the cutter (IFS tool change). The
    // rule's weight is the sequential progress, like any profile match.
    send_status_update({{"toolhead", {{"position", {-2.0, -3.0, 10.0}}}}});
    REQUIRE(get_current_phase() == PrintStartPhase::PURGING);
    REQUIRE(get_current_message() == "Changing filament...");
    REQUIRE(get_current_progress() == 30);
}

TEST_CASE_METHOD(PrintStartCollectorSequentialFixture,
                 "Status-signal holds do not re-fire; falling false re-arms",
                 "[print][collector][status_signals]") {
    // A BED_MESH-mapped rule makes a re-fire observable through the sub-phase
    // relabel path: apply_profile_match() relabels BED_MESH on a message
    // change, so an illegitimate re-fire would clobber a console label.
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"({"name":"edge",)"
        R"("response_patterns":[{"pattern":"sweep marker","phase":"BED_MESH","message":"Loading Bed Mesh...","weight":10}],)"
        R"("status_signals":[{"name":"sweep_zone","object":"toolhead",)"
        R"("when":[{"field":"position","index":1,"op":"gt","value":100}],)"
        R"("phase":"BED_MESH","message":"Sweeping...","weight":10}]})"));
    REQUIRE(profile != nullptr);
    collector().set_profile(profile);
    collector().start();
    drain_async_updates();

    // Rising edge fires.
    send_status_update({{"toolhead", {{"position", {110.0, 120.0, 5.0}}}}});
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    REQUIRE(get_current_message() == "Sweeping...");

    // A console BED_MESH line relabels the same phase - existing semantics.
    send_gcode_response("sweep marker");
    REQUIRE(get_current_message() == "Loading Bed Mesh...");

    // HOLD: a new frame while the predicate still holds must not re-fire and
    // clobber the console relabel.
    send_status_update({{"toolhead", {{"position", {115.0, 125.0, 5.0}}}}});
    REQUIRE(get_current_message() == "Loading Bed Mesh...");

    // Predicate falls false - the rule re-arms.
    send_status_update({{"toolhead", {{"position", {10.0, 12.0, 5.0}}}}});

    // The next rising edge fires again (BED_MESH relabel applies once more).
    send_status_update({{"toolhead", {{"position", {110.0, 130.0, 5.0}}}}});
    REQUIRE(get_current_message() == "Sweeping...");
}

TEST_CASE_METHOD(PrintStartCollectorSequentialFixture,
                 "Status-signal match is confirmation, not narration",
                 "[print][collector][status_signals]") {
    collector().start();
    drain_async_updates();

    SECTION("narration first: the rule may not clobber its label") {
        send_gcode_response("// State: KAMP PRIMING...");
        REQUIRE(get_current_phase() == PrintStartPhase::PURGING);
        REQUIRE(get_current_message() == "Priming nozzle...");
        REQUIRE(get_current_progress() == 90);

        send_status_update({{"toolhead", {{"position", {-2.0, -3.0, 10.0}}}}});
        // PURGING is already detected: the physical signal confirms it but
        // cannot relabel or reset progress.
        REQUIRE(get_current_message() == "Priming nozzle...");
        REQUIRE(get_current_progress() == 90);
    }

    SECTION("rule first: later narration supersedes the inferred label") {
        send_status_update({{"toolhead", {{"position", {-2.0, -3.0, 10.0}}}}});
        REQUIRE(get_current_phase() == PrintStartPhase::PURGING);
        REQUIRE(get_current_message() == "Changing filament...");

        // Console signal formats apply through their own path, so the
        // narration relabels the phase the rule inferred - inference is
        // confirmation and never fights later narration.
        send_gcode_response("// State: KAMP PRIMING...");
        REQUIRE(get_current_message() == "Priming nozzle...");
        REQUIRE(get_current_progress() == 90);
    }
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A status-signal match leaves the proactive detector armed",
                 "[print][collector][status_signals][proactive]") {
    collector().start();
    drain_async_updates();
    collector().enable_fallbacks();

    // The default profile's heating rules watch heater_bed and extruder - the
    // same frames the proactive detector reads. A rule holding is inference,
    // not the firmware narrating, so it must not gate that detector off.
    client().dispatch_status_update({{"heater_bed", {{"temperature", 23.5}, {"target", 60.0}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);

    // Mid-G28 with the bed still climbing. Only the proactive detector can
    // reach HOMING from here: the heating correction beneath it never leaves
    // the two heating phases, so a gated-off detector shows HEATING_BED.
    lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "xy");
    set_all_temps(/*bed*/ 235, 600, /*ext*/ 0, 0);
    tick_fallbacks();

    INFO("phase=" << static_cast<int>(get_current_phase()) << " msg=" << get_current_message());
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture, "Default heating rules fire only on a real edge",
                 "[print][collector][status_signals]") {
    collector().start();
    drain_async_updates();

    // No target: nothing is heating.
    client().dispatch_status_update({{"heater_bed", {{"temperature", 23.5}, {"target", 0}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::INITIALIZING);

    // Within two degrees of target: the rule's own margin says not heating.
    client().dispatch_status_update({{"heater_bed", {{"temperature", 59.0}, {"target", 60.0}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::INITIALIZING);

    // A delta frame without the target field cannot resolve the AND-list, so
    // it does not fire - and it re-arms nothing.
    client().dispatch_status_update({{"heater_bed", {{"temperature", 23.5}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::INITIALIZING);

    // A cold heater with a target is the edge.
    client().dispatch_status_update({{"extruder", {{"temperature", 25.0}, {"target", 210.0}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
}

// Simulated-Clock Scaling
//
// The collector measures how long a pre-print takes. Reading the simulated
// clock is what lets a mock run reach a 700-second pre-print without spending
// 700 real seconds on it, and what keeps the numbers it records identical at
// every --sim-speed.

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "PrintStartCollector: phase durations come from the simulated clock",
                 "[print][collector][simclock]") {
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));

    start_and_settle();

    // Enter a phase the collector timestamps, with no time on the clock yet.
    client().dispatch_status_update({{"heater_bed", {{"temperature", 23.5}, {"target", 60.0}}}});
    drain_async_updates();
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);
    REQUIRE(collector().get_current_phase_elapsed_seconds() == 0);

    clock.advance(std::chrono::seconds(701));
    CHECK(collector().get_current_phase_elapsed_seconds() == 701);
    PrintStartCollectorTestAccess::run_eta_update(collector());
    drain_async_updates();
    CHECK(lv_subject_get_int(state().print_state().get_preprint_elapsed_subject()) == 701);
}

// DECLARED HOLDS
//
// A profile pattern can name a capture group holding minutes the printer will
// spend without a word (cosmos_cc1: "Heatsoak: 10.0m", then a silent G4).

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A declared hold counts as the printer talking until it ends",
                 "[print][collector][timeout][hold]") {
    auto profile = PrintStartProfile::load("cosmos_cc1");
    REQUIRE_FALSE(profile->is_default());
    collector().set_profile(std::move(profile));
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
    set_all_temps(1050, 1050, 2600, 2600);
    collector().start();
    drain_async_updates();
    collector().enable_fallbacks();
    PrintStartCollectorTestAccess::set_predicted_total(collector(), 0.0f);
    PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 400);

    SECTION("announced on the console") {
        send_gcode_response("// Heatsoak: 10.0m");
    }
    SECTION("announced only in the display text") {
        client().dispatch_status_update({{"display_status", {{"message", "Heatsoak: 10.0m"}}}});
        drain_async_updates();
    }
    REQUIRE(get_current_phase() == PrintStartPhase::SOAKING);

    // Both heaters at target and nothing said, five seconds short of the hold.
    clock.advance(std::chrono::seconds(595));
    tick_fallbacks();
    REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);

    // The ten minutes, then the usual 90s of quiet.
    clock.advance(std::chrono::seconds(96));
    tick_fallbacks();
    REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A declared hold is left out of the time the ceiling measures",
                 "[print][collector][timeout][ceiling][hold]") {
    // A soak announced late in a long pre-print does not spend the ceiling:
    // the minutes it holds are the printer doing what it said it would.
    auto profile = PrintStartProfile::load("cosmos_cc1");
    REQUIRE_FALSE(profile->is_default());
    collector().set_profile(std::move(profile));
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
    // A bed that never comes within 2C, so only the ceiling can end this.
    set_all_temps(1000, 1050, 2600, 2600);
    collector().start();
    drain_async_updates();
    collector().enable_fallbacks();
    PrintStartCollectorTestAccess::set_predicted_total(collector(), 0.0f);
    PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 1700);

    // The console line and its display copy announce one hold, not two.
    send_gcode_response("// Heatsoak: 10.0m");
    client().dispatch_status_update({{"display_status", {{"message", "Heatsoak: 10.0m"}}}});
    drain_async_updates();

    // The hold ends at 2300s. At 2395s the printer has been quiet for 95s, but
    // only 1795s of the pre-print were not held.
    clock.advance(std::chrono::seconds(695));
    tick_fallbacks();
    REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);

    clock.advance(std::chrono::seconds(20));
    tick_fallbacks();
    REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A printer that keeps announcing holds still ends at the backstop",
                 "[print][collector][timeout][ceiling][hold]") {
    // Each announcement extends the hold by the minute since the last one, so
    // held time keeps pace with the clock. The backstop leaves out at most one
    // ceiling of it: without predictions, 1800s held and 3600s unheld.
    auto profile = PrintStartProfile::load("cosmos_cc1");
    REQUIRE_FALSE(profile->is_default());
    collector().set_profile(std::move(profile));
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));
    set_all_temps(1000, 1050, 2600, 2600);
    collector().start();
    drain_async_updates();
    collector().enable_fallbacks();
    PrintStartCollectorTestAccess::set_predicted_total(collector(), 0.0f);
    PrintStartCollectorTestAccess::set_elapsed_seconds(collector(), 3500);

    int elapsed_s = 3500;
    for (; elapsed_s < 5400; elapsed_s += 60) {
        CAPTURE(elapsed_s);
        send_gcode_response("// Heatsoak: 30.0m");
        tick_fallbacks();
        REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);
        clock.advance(std::chrono::seconds(60));
    }

    CAPTURE(elapsed_s);
    send_gcode_response("// Heatsoak: 30.0m");
    tick_fallbacks();
    REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
}

// COSMOS (Elegoo Centauri Carbon) pre-print replay

/// How a COSMOS replay departs from the recorded print.
struct CosmosReplayVariant {
    /// The heat soak as COSMOS prints it (cosmos.conf heatsoak, 0-30 minutes).
    const char* heatsoak_minutes = "1.0";
    /// false: SMART_PARK and LINE_PURGE print nothing, as with adaptive_purge
    /// off or KAMP's verbose output disabled.
    bool narrates_park_and_purge = true;
};

/**
 * @brief Replay a real Centauri Carbon PRINT_START through the collector
 *
 * From klippy.log of a COSMOS 26.08 print on 2026-09-14 (cold start, 105C bed,
 * 260C nozzle). Heater readings are the log's once-a-second stats sampled at
 * the collector's 5s tick; console lines sit where the log records them,
 * relative to "Starting SD card print". The skew line is not in the log
 * (RESPOND PREFIX goes out raw), so it sits where LINE_PURGE ends.
 *
 * Klipper echoes nothing from inside the macro: the M190 wait is eight minutes
 * of temperature reports and nothing else. The timeline runs on a manual
 * simulated clock, so every stamp the collector takes is where the print put it.
 */
class CosmosPrintStartReplayFixture : public PrintStartCollectorHeaterFixture {
  public:
    struct Result {
        std::string trace;           ///< "second:PHASE" for every phase change
        int completed_at_ms{-1};     ///< timeline position of COMPLETE, -1 if never
        float first_prediction_s{0}; ///< prediction once the heater targets are set
    };

    CosmosPrintStartReplayFixture() {
        ThermalRateManager::instance().reset();
        auto profile = PrintStartProfile::load("cosmos_cc1");
        have_profile_ = !profile->is_default();
        collector().set_profile(std::move(profile));
    }

    ~CosmosPrintStartReplayFixture() override {
        // The collector reads the process-wide manager; later tests must not
        // inherit this printer's rates.
        ThermalRateManager::instance().reset();
    }

    bool have_profile_ = false;

    Result replay(const CosmosReplayVariant& variant = CosmosReplayVariant{}) {
        struct Sample {
            int t_s;
            int bed, bed_target, ext, ext_target; // decidegrees
        };
        // clang-format off
        static constexpr Sample kSamples[] = {
        {0, 245, 0, 266, 0}, {5, 250, 1050, 384, 1400}, {10, 261, 1050, 628, 1400}, {15, 274, 1050, 830, 1400},
        {20, 289, 1050, 1027, 1400}, {25, 304, 1050, 1210, 1400}, {30, 320, 1050, 1358, 1400}, {35, 332, 1050, 1404, 1400},
        {40, 347, 1050, 1412, 1400}, {45, 359, 1050, 1423, 1400}, {50, 373, 1050, 1403, 1400}, {55, 385, 1050, 1403, 1400},
        {60, 398, 1050, 1406, 1400}, {65, 410, 1050, 1395, 1400}, {70, 424, 1050, 1404, 1400}, {75, 437, 1050, 1400, 1400},
        {80, 449, 1050, 1398, 1400}, {85, 459, 1050, 1405, 1400}, {90, 470, 1050, 1396, 1400}, {95, 482, 1050, 1403, 1400},
        {100, 493, 1050, 1399, 1400}, {105, 504, 1050, 1398, 1400}, {110, 516, 1050, 1404, 1400}, {115, 526, 1050, 1396, 1400},
        {120, 537, 1050, 1403, 1400}, {125, 546, 1050, 1398, 1400}, {130, 557, 1050, 1399, 1400}, {135, 566, 1050, 1404, 1400},
        {140, 576, 1050, 1396, 1400}, {145, 586, 1050, 1404, 1400}, {150, 597, 1050, 1399, 1400}, {155, 606, 1050, 1399, 1400},
        {160, 615, 1050, 1404, 1400}, {165, 626, 1050, 1396, 1400}, {170, 635, 1050, 1404, 1400}, {175, 644, 1050, 1397, 1400},
        {180, 654, 1050, 1401, 1400}, {185, 662, 1050, 1400, 1400}, {190, 672, 1050, 1399, 1400}, {195, 680, 1050, 1402, 1400},
        {200, 688, 1050, 1398, 1400}, {205, 697, 1050, 1403, 1400}, {210, 704, 1050, 1397, 1400}, {215, 714, 1050, 1403, 1400},
        {220, 721, 1050, 1397, 1400}, {225, 729, 1050, 1403, 1400}, {230, 738, 1050, 1398, 1400}, {235, 744, 1050, 1402, 1400},
        {240, 752, 1050, 1399, 1400}, {245, 759, 1050, 1399, 1400}, {250, 767, 1050, 1401, 1400}, {255, 775, 1050, 1398, 1400},
        {260, 782, 1050, 1402, 1400}, {265, 790, 1050, 1397, 1400}, {270, 796, 1050, 1403, 1400}, {275, 803, 1050, 1397, 1400},
        {280, 810, 1050, 1403, 1400}, {285, 818, 1050, 1397, 1400}, {290, 825, 1050, 1403, 1400}, {295, 831, 1050, 1398, 1400},
        {300, 838, 1050, 1402, 1400}, {305, 844, 1050, 1399, 1400}, {310, 850, 1050, 1401, 1400}, {315, 857, 1050, 1400, 1400},
        {320, 864, 1050, 1399, 1400}, {325, 870, 1050, 1401, 1400}, {330, 876, 1050, 1399, 1400}, {335, 883, 1050, 1402, 1400},
        {340, 889, 1050, 1398, 1400}, {345, 894, 1050, 1403, 1400}, {350, 900, 1050, 1397, 1400}, {355, 907, 1050, 1403, 1400},
        {360, 913, 1050, 1397, 1400}, {365, 919, 1050, 1403, 1400}, {370, 925, 1050, 1397, 1400}, {375, 931, 1050, 1403, 1400},
        {380, 937, 1050, 1397, 1400}, {385, 943, 1050, 1403, 1400}, {390, 949, 1050, 1397, 1400}, {395, 954, 1050, 1403, 1400},
        {400, 960, 1050, 1398, 1400}, {405, 965, 1050, 1402, 1400}, {410, 971, 1050, 1399, 1400}, {415, 976, 1050, 1400, 1400},
        {420, 981, 1050, 1400, 1400}, {425, 986, 1050, 1399, 1400}, {430, 992, 1050, 1402, 1400}, {435, 997, 1050, 1398, 1400},
        {440, 1002, 1050, 1403, 1400}, {445, 1006, 1050, 1397, 1400}, {450, 1010, 1050, 1403, 1400}, {455, 1015, 1050, 1397, 1400},
        {460, 1020, 1050, 1403, 1400}, {465, 1024, 1050, 1397, 1400}, {470, 1029, 1050, 1403, 1400}, {475, 1032, 1050, 1397, 1400},
        {480, 1037, 1050, 1403, 1400}, {485, 1041, 1050, 1398, 1400}, {490, 1044, 1050, 1402, 1400}, {495, 1047, 1050, 1398, 1400},
        {500, 1049, 1050, 1402, 1400}, {505, 1052, 1050, 1399, 1400}, {510, 1054, 1050, 1401, 1400}, {515, 1056, 1050, 1399, 1400},
        {520, 1057, 1050, 1400, 1400}, {525, 1058, 1050, 1400, 1400}, {530, 1058, 1050, 1400, 1400}, {535, 1058, 1050, 1401, 1400},
        {540, 1059, 1050, 1399, 1400}, {545, 1059, 1050, 1400, 2600}, {550, 1059, 1050, 1555, 2600}, {555, 1059, 1050, 1742, 2600},
        {560, 1058, 1050, 1905, 2600}, {565, 1057, 1050, 2046, 2600}, {570, 1057, 1050, 2186, 2600}, {575, 1057, 1050, 2317, 2600},
        {580, 1056, 1050, 2431, 2600}, {585, 1055, 1050, 2550, 2600}, {590, 1054, 1050, 2590, 2600}, {595, 1053, 1050, 2616, 2600},
        {600, 1053, 1050, 2617, 2600}, {605, 1052, 1050, 2601, 2600}, {610, 1051, 1050, 2606, 2600}, {615, 1051, 1050, 2597, 2600},
        {620, 1050, 1050, 2598, 2600},
        };
        // clang-format on

        struct Narration {
            int t_ms;
            std::string console;
            std::string display; ///< SET_DISPLAY_TEXT also lands in display_status
        };
        // The recorded soak narrates at 484.4s and holds the heaters through the
        // 540s sample; a longer soak moves everything after it later.
        constexpr int kSoakNarrationMs = 484400;
        constexpr int kSoakHeldThroughS = 540;
        const int extra_s =
            static_cast<int>(std::lround((std::stod(variant.heatsoak_minutes) - 1.0) * 60.0));
        const int extra_ms = extra_s * 1000;
        const std::string soak = std::string("Heatsoak: ") + variant.heatsoak_minutes + "m";
        std::vector<Narration> narration = {
            {kSoakNarrationMs, "// " + soak, soak},
            {542500 + extra_ms, "// Using default bed mesh", "Using default bed mesh"},
            {542600 + extra_ms, "// Smart Park location: 41.0714,33.0046.", ""},
            {605600 + extra_ms,
             "// KAMP purge is not using firmware retraction, it is recommended to configure it.",
             ""},
            {605700 + extra_ms,
             "// KAMP purge starting at 113.0002, 33.0046 and purging 30.0mm of filament, "
             "requested flow rate is 12.0mm3/s.",
             ""},
            {618500 + extra_ms,
             "Info: No skew profile defined. If skew correction is desired, create "
             "'my_skew_profile' in printer.cfg",
             ""},
        };
        if (!variant.narrates_park_and_purge) {
            narration.erase(std::remove_if(narration.begin(), narration.end(),
                                           [](const Narration& n) {
                                               return n.console.find("Smart Park") !=
                                                          std::string::npos ||
                                                      n.console.find("KAMP") != std::string::npos;
                                           }),
                            narration.end());
        }
        // Through the extra soak time the heaters read what they read at 540s.
        std::vector<Sample> timeline;
        for (const Sample& s : kSamples) {
            if (s.t_s > kSoakHeldThroughS) {
                timeline.push_back({s.t_s + extra_s, s.bed, s.bed_target, s.ext, s.ext_target});
                continue;
            }
            timeline.push_back(s);
            if (s.t_s == kSoakHeldThroughS) {
                for (int t = s.t_s + 5; t <= s.t_s + extra_s; t += 5) {
                    timeline.push_back({t, s.bed, s.bed_target, s.ext, s.ext_target});
                }
            }
        }
        // The M190 wait releases just before the heat soak narration; M109
        // starts with the smart park and reports until the nozzle arrives.
        constexpr int kBedWaitEndMs = 484400;
        const int nozzle_wait_start_ms = 543600 + extra_ms;
        const int nozzle_wait_end_ms = 587600 + extra_ms;

        Result result;
        int now_ms = 0;
        PrintStartPhase shown = PrintStartPhase::IDLE;
        const auto advance_to = [&](int t_ms) {
            clock_.advance(std::chrono::milliseconds(t_ms - now_ms));
            now_ms = t_ms;
        };
        const auto note_phase = [&]() {
            drain_async_updates();
            drain_async_updates();
            const PrintStartPhase phase = get_current_phase();
            if (phase == shown) {
                return;
            }
            shown = phase;
            if (!result.trace.empty()) {
                result.trace += ' ';
            }
            result.trace +=
                std::to_string(now_ms / 1000) + ":" + std::string(print_start_phase_name(phase));
            if (phase == PrintStartPhase::COMPLETE) {
                result.completed_at_ms = now_ms;
            }
        };

        const Sample& first = kSamples[0];
        set_all_temps(first.bed, first.bed_target, first.ext, first.ext_target);
        collector().start();
        collector().enable_fallbacks();
        note_phase();

        size_t next = 0;
        for (const Sample& s : timeline) {
            while (next < narration.size() && narration[next].t_ms <= s.t_s * 1000) {
                const Narration& n = narration[next++];
                advance_to(n.t_ms);
                send_gcode_response(n.console);
                if (!n.display.empty()) {
                    client().dispatch_status_update({{"display_status", {{"message", n.display}}}});
                }
                note_phase();
            }
            if (result.completed_at_ms >= 0) {
                break;
            }

            advance_to(s.t_s * 1000);
            set_all_temps(s.bed, s.bed_target, s.ext, s.ext_target);
            const bool waiting = (s.bed_target > 0 && now_ms < kBedWaitEndMs) ||
                                 (now_ms >= nozzle_wait_start_ms && now_ms <= nozzle_wait_end_ms);
            if (waiting) {
                char report[64];
                std::snprintf(report, sizeof(report), "B:%.1f /%.1f T0:%.1f /%.1f", s.bed / 10.0,
                              s.bed_target / 10.0, s.ext / 10.0, s.ext_target / 10.0);
                send_gcode_response(report);
            }
            collector().check_fallback_completion();
            // Before any heating is measured, the prediction is the defaults'.
            if (s.bed_target > 0 && result.first_prediction_s == 0.0f) {
                result.first_prediction_s =
                    PrintStartCollectorTestAccess::get_predicted_total(collector());
            }
            PrintStartCollectorTestAccess::run_eta_update(collector());
            note_phase();
        }
        return result;
    }

  private:
    /// The default phases a first print on this printer reads, and no saved history.
    PreprintConfigScope config_{"Elegoo Centauri Carbon"};
    helix::sim::SimulatedClock::ManualScope clock_{helix::sim::SimSpeed::of(1.0)};
};

TEST_CASE_METHOD(CosmosPrintStartReplayFixture,
                 "PrintStartCollector: a long COSMOS heat soak holds the pre-print open",
                 "[print][collector][cosmos][integration]") {
    REQUIRE(have_profile_);
    // The soak is one "Heatsoak: 10.0m" line, then ten silent minutes of G4
    // with both heaters already at target: nothing else the collector can see
    // says the printer is still working.
    ThermalRateManager::instance().apply_archetype_defaults(256.0f, "Elegoo Centauri Carbon");

    CosmosReplayVariant variant;
    variant.heatsoak_minutes = "10.0";
    const Result result = replay(variant);
    CAPTURE(result.trace);
    REQUIRE(result.trace == "0:INITIALIZING 5:HEATING_BED 484:SOAKING 1082:BED_MESH "
                            "1082:HEATING_NOZZLE 1145:PURGING 1158:COMPLETE");
    REQUIRE(result.completed_at_ms == 618500 + 540000);
}

// REAL FORGE-X 1.4.2 PRE-PRINT REPLAY
//
// An AD5M Pro on Forge-X 1.4.2 (2026-10-15, KAMP, ABS 105/265): the console
// (tests/fixtures/forgex_142_console.txt), the heaters every 5s
// (tests/fixtures/forgex_142_heaters.txt) and the operation_context frames,
// at their real times. 1.4.2 prints no "// State:" lines; it narrates through
// operation_context, which the capture did not record. kForgeXContextFrames
// rebuilds it from the macros (base.cfg START_PRINT, KAMP, CLEAR_NOZZLE,
// _WAIT_TEMPERATURE) against the console, as the deltas Moonraker sends.

namespace {
struct ForgeXFrame {
    const char* at; ///< HH:MM:SS.mmm
    const char* fields;
};

// clang-format off
const ForgeXFrame kForgeXContextFrames[] = {
    {"16:19:29.110", R"({"context_types":["print"],"current_state":null})"},
    {"16:19:31.730", R"({"current_state":"CHECKING FILE"})"},
    {"16:19:33.000", R"({"current_state":"HOMING"})"},
    {"16:19:37.400", R"({"current_state":"LEVELING"})"},
    {"16:19:37.440", R"({"context_types":["print","kamp"],"current_state":null})"},
    {"16:19:37.444", R"({"context_types":["print","kamp","nozzle_clean"]})"},
    {"16:19:37.600", R"({"current_state":"HEATING"})"},
    {"16:19:45.640", R"({"current_state":"HEATING BED"})"},
    {"16:27:12.290", R"({"current_state":"HEATING NOZZLE"})"},
    {"16:28:01.640", R"({"current_state":"PREPARING TO CLEAN"})"},
    {"16:28:15.950", R"({"current_state":"CLEANING"})"},
    {"16:28:24.440", R"({"current_state":"COOLING NOZZLE"})"},
    {"16:30:16.120", R"({"current_state":"FINISHING"})"},
    {"16:30:17.400", R"({"context_types":["print","kamp"],"current_state":"LEVELING"})"},
    {"16:32:44.605", R"({"context_types":["print"],"current_state":"PARKING"})"},
    {"16:32:46.690", R"({"current_state":"HEATING NOZZLE"})"},
    {"16:33:22.920", R"({"current_state":"PARKING"})"},
    {"16:33:23.120", R"({"current_state":"PRIMING"})"},
    {"16:33:37.500", R"({"current_state":"PRINTING"})"},
};
// clang-format on

int forgex_clock_ms(const std::string& hhmmss) {
    int h = 0, m = 0;
    double sec = 0.0;
    if (std::sscanf(hhmmss.c_str(), "%d:%d:%lf", &h, &m, &sec) != 3) {
        return -1;
    }
    return static_cast<int>(std::lround((h * 3600 + m * 60 + sec) * 1000.0));
}

/// Fixture lines "HH:MM:SS.mmm rest", '#' lines skipped.
std::vector<std::pair<int, std::string>> read_forgex_fixture(const std::string& name) {
    std::vector<std::pair<int, std::string>> rows;
    std::ifstream f(collector_fixture_dir() + name);
    for (std::string raw; std::getline(f, raw);) {
        if (raw.empty() || raw[0] == '#') {
            continue;
        }
        rows.emplace_back(forgex_clock_ms(raw.substr(0, 12)), raw.substr(13));
    }
    return rows;
}
} // namespace

class ForgeXPrintStartReplayFixture : public ForgeXCollectorFixture {
  public:
    struct Result {
        std::string trace;          ///< "second:PHASE" for every phase change
        int completed_at_ms{-1};    ///< timeline position of COMPLETE, -1 if never
        int mesh_entered_at_ms{-1}; ///< first BED_MESH, -1 if never
        int mesh_probes_at_entry{-1};
        int mesh_probe_current{0}; ///< when the mesh ended
        int mesh_probe_total{0};
        std::string mesh_message;    ///< the last mesh label
        float first_prediction_s{0}; ///< prediction once the bed target is set
        float cooldown_prediction_s{0};
        float max_prediction_s{0};        ///< highest prediction once the bed target is set
        float min_prediction_s{1.0e9f};   ///< lowest prediction once the bed target is set
        bool live_step_at_priming{false}; ///< in_live_preprint_step() once priming starts
        bool live_step_at_complete{true};
        std::string predictions; ///< "second:total" at every heater sample
    };

    ForgeXPrintStartReplayFixture() {
        ThermalRateManager::instance().reset();
        // What the printer answered: the clean cleared the live mesh, so the
        // denominator comes from [bed_mesh] probe_count.
        client().set_config_bed_mesh_probe_count(5, 5);
        client().gcode_script("BED_MESH_CLEAR");
    }

    ~ForgeXPrintStartReplayFixture() override {
        ThermalRateManager::instance().reset();
    }

    /// @param history_total_s Seconds of one saved pre-print, or 0 for none.
    Result replay(int history_total_s = 0) {
        struct Event {
            int ms;
            enum Kind { CONSOLE, HEATERS, FRAME } kind;
            std::string text;
        };
        std::vector<Event> events;
        for (auto& [ms, text] : read_forgex_fixture("forgex_142_console.txt")) {
            std::string line;
            for (size_t i = 0; i < text.size(); ++i) {
                if (text[i] == '\\' && i + 1 < text.size()) {
                    line += text[i + 1] == 'n' ? '\n' : text[i + 1];
                    ++i;
                } else {
                    line += text[i];
                }
            }
            events.push_back({ms, Event::CONSOLE, line});
        }
        for (auto& [ms, text] : read_forgex_fixture("forgex_142_heaters.txt")) {
            events.push_back({ms, Event::HEATERS, text});
        }
        for (const ForgeXFrame& f : kForgeXContextFrames) {
            events.push_back({forgex_clock_ms(f.at), Event::FRAME, f.fields});
        }
        REQUIRE(events.size() == 159 + 172 + std::size(kForgeXContextFrames));
        std::stable_sort(events.begin(), events.end(),
                         [](const Event& a, const Event& b) { return a.ms < b.ms; });

        const int t0 = forgex_clock_ms("16:19:28.442"); // SDCARD_PRINT_FILE
        // The priming line's first extrusion: print_duration starts counting.
        const int priming_ms = forgex_clock_ms("16:33:23.130") - t0;
        bool priming_seen = false;
        const int cooldown_ms = forgex_clock_ms("16:29:30.000") - t0;
        Result result;
        int now_ms = 0;
        PrintStartPhase shown = PrintStartPhase::IDLE;
        const auto note_phase = [&]() {
            drain_async_updates();
            drain_async_updates();
            const PrintStartPhase phase = get_current_phase();
            if (phase == PrintStartPhase::BED_MESH) {
                result.mesh_message = get_current_message();
                result.mesh_probe_current =
                    PrintStartCollectorTestAccess::get_mesh_probe_current(collector());
                result.mesh_probe_total =
                    PrintStartCollectorTestAccess::get_mesh_probe_total(collector());
            }
            if (phase == shown) {
                return;
            }
            shown = phase;
            if (!result.trace.empty()) {
                result.trace += ' ';
            }
            result.trace +=
                std::to_string(now_ms / 1000) + ":" + std::string(print_start_phase_name(phase));
            if (phase == PrintStartPhase::COMPLETE) {
                result.completed_at_ms = now_ms;
            }
            if (phase == PrintStartPhase::BED_MESH && result.mesh_entered_at_ms < 0) {
                result.mesh_entered_at_ms = now_ms;
                result.mesh_probes_at_entry = result.mesh_probe_current;
            }
        };

        set_all_temps(275, 0, 348, 0);
        collector().start();
        collector().enable_fallbacks();
        if (history_total_s > 0) {
            helix::PreprintEntry entry{};
            entry.total_seconds = history_total_s;
            entry.timestamp = 1;
            entry.phase_durations = {{static_cast<int>(PrintStartPhase::CLEANING), 120}};
            entry.temp_bucket = 1;
            entry.window = helix::PreprintWindow::PrinterEdge;
            PrintStartCollectorTestAccess::load_prediction_entries(collector(), {entry});
        }
        note_phase();

        for (const Event& e : events) {
            const int at = e.ms - t0;
            clock_.advance(std::chrono::milliseconds(at - now_ms));
            now_ms = at;
            switch (e.kind) {
            case Event::CONSOLE:
                send_gcode_response(e.text);
                break;
            case Event::FRAME:
                context(json::parse(e.text));
                break;
            case Event::HEATERS: {
                float bed = 0, ext = 0;
                int bed_target = 0, ext_target = 0;
                REQUIRE(std::sscanf(e.text.c_str(), "%f %d %f %d", &bed, &bed_target, &ext,
                                    &ext_target) == 4);
                set_all_temps(static_cast<int>(std::lround(bed * 10)), bed_target * 10,
                              static_cast<int>(std::lround(ext * 10)), ext_target * 10);
                collector().check_fallback_completion();
                if (bed_target > 0 && result.first_prediction_s == 0.0f) {
                    result.first_prediction_s =
                        PrintStartCollectorTestAccess::get_predicted_total(collector());
                }
                const float predicted =
                    PrintStartCollectorTestAccess::get_predicted_total(collector());
                if (now_ms >= cooldown_ms && result.cooldown_prediction_s == 0.0f) {
                    result.cooldown_prediction_s = predicted;
                }
                if (bed_target > 0) {
                    result.max_prediction_s = std::max(result.max_prediction_s, predicted);
                    result.min_prediction_s = std::min(result.min_prediction_s, predicted);
                }
                result.predictions += std::to_string(now_ms / 1000) + ":" +
                                      std::to_string(static_cast<int>(predicted)) + " ";
                PrintStartCollectorTestAccess::run_eta_update(collector());
                break;
            }
            }
            note_phase();
            if (!priming_seen && now_ms >= priming_ms) {
                priming_seen = true;
                result.live_step_at_priming = collector().in_live_preprint_step();
            }
            if (result.completed_at_ms >= 0) {
                result.live_step_at_complete = collector().in_live_preprint_step();
                break;
            }
        }
        return result;
    }

  private:
    PreprintConfigScope config_{"FlashForge Adventurer 5M Pro (ForgeX)"};
    helix::sim::SimulatedClock::ManualScope clock_{helix::sim::SimSpeed::of(1.0)};
};

TEST_CASE_METHOD(ForgeXPrintStartReplayFixture,
                 "PrintStartCollector: real Forge-X 1.4.2 pre-print completes at PRINTING",
                 "[print][collector][forge_x][integration]") {
    constexpr float kBedXMax = 220.0f;
    int history_total_s = 0;
    float min_prediction_s = 0.0f;
    float max_prediction_s = 1.0e6f;
    float max_whole_run_s = 849.0f * 1.3f;

    SECTION("with the size-guess heating rates") {
        ThermalRateManager::instance().apply_archetype_defaults(kBedXMax, "");
    }
    SECTION("with the heating rates from the printer database") {
        ThermalRateManager::instance().apply_archetype_defaults(
            kBedXMax, "FlashForge Adventurer 5M Pro (ForgeX)");
        // The first print is predicted within 15% of the 849s it took.
        min_prediction_s = 849.0f * 0.85f;
        max_prediction_s = 849.0f * 1.15f;
    }
    SECTION("with a history shorter than this pre-print") {
        // A saved pre-print a timeout cut short, recording no heating: the
        // start pays at least its own heating, so the short history cannot
        // pull the deadline in front of the silent nozzle cool-down.
        ThermalRateManager::instance().apply_archetype_defaults(kBedXMax, "");
        history_total_s = 380;
    }

    const Result result = replay(history_total_s);
    CAPTURE(result.trace, result.first_prediction_s, result.cooldown_prediction_s,
            result.mesh_message);
    if (history_total_s > 0) {
        // The trace heats from HEATING_BED (9s) to CLEANING (513s).
        constexpr float kTraceHeatingS = 513.0f - 9.0f;
        REQUIRE(result.cooldown_prediction_s > static_cast<float>(history_total_s));
        REQUIRE(result.cooldown_prediction_s >= kTraceHeatingS);
    }

    // The pre-print ends at print/PRINTING (849.1s), not at the clean's
    // FINISHING (647.7s) or any timeout before it.
    REQUIRE(result.completed_at_ms == 849058);
    REQUIRE(result.trace == "0:INITIALIZING 4:HOMING 9:HEATING_BED 463:HEATING_NOZZLE "
                            "513:CLEANING 648:BED_MESH 796:HEATING_NOZZLE 834:PURGING "
                            "849:COMPLETE");

    // The mesh starts at kamp/LEVELING (648.96s), not at the print's LEVELING
    // (8.96s), and the two cleaning probes are not its first points.
    REQUIRE(result.mesh_entered_at_ms == 648958);
    REQUIRE(result.mesh_probes_at_entry == 0);
    REQUIRE(result.mesh_probe_total == 25);
    REQUIRE(result.mesh_probe_current == 25);
    REQUIRE(result.mesh_message == "Creating bed mesh (25/25)");

    // The priming line starts print_duration 14s before PRINTING. This printer
    // reports layers, so only layer 1 completes; one that did not would fall
    // back to first extrusion, which the priming step holds.
    REQUIRE(result.live_step_at_priming);
    REQUIRE_FALSE(MoonrakerManager::should_complete_preprint(
        /*printer_reports_layers=*/false, /*current_layer=*/0, /*print_duration=*/1,
        /*seen_layer_zero=*/false, /*layer_advanced=*/false, result.live_step_at_priming));
    REQUIRE_FALSE(result.live_step_at_complete);

    REQUIRE(result.first_prediction_s >= min_prediction_s);
    REQUIRE(result.first_prediction_s <= max_prediction_s);
    // With the database rates the bed's fast first degrees do not drag the
    // estimate down while it climbs.
    REQUIRE(result.min_prediction_s >= min_prediction_s);
    // The prediction holds near the real length through the whole pre-print,
    // the slow last degrees of the bed included.
    INFO(result.predictions);
    REQUIRE(result.max_prediction_s <= max_whole_run_s);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "A bed mesh with no probing under way gives way to the nozzle heat after it",
                 "[print][collector][heating][mesh]") {
    // A stored mesh loads in under a second, and a macro that goes on to heat
    // the nozzle to print temperature without a word leaves nothing else to
    // move the display off the mesh.
    helix::sim::SimulatedClock::ManualScope clock(helix::sim::SimSpeed::of(1.0));

    SECTION("a nozzle target raised after the mesh began") {
        set_all_temps(1050, 1050, 1400, 1400);
        collector().start();
        drain_async_updates();
        collector().enable_fallbacks();
        tick_fallbacks();
        send_gcode_response("BED_MESH_CALIBRATE");
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);

        set_all_temps(1050, 1050, 1400, 2600); // M109 S260
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);

        SECTION("gives way once the nozzle climbs") {
            set_all_temps(1050, 1050, 1600, 2600);
            tick_fallbacks();
            REQUIRE(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
        }

        SECTION("keeps the mesh while a probe line is recent") {
            send_gcode_response("// probe at 100.000,100.000 is z=0.031000");
            set_all_temps(1050, 1050, 1600, 2600);
            tick_fallbacks();
            REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);

            clock.advance(std::chrono::seconds(31));
            set_all_temps(1050, 1050, 1800, 2600);
            tick_fallbacks();
            REQUIRE(get_current_phase() == PrintStartPhase::HEATING_NOZZLE);
        }
    }

    SECTION("a nozzle still climbing to the target it had when the mesh began") {
        set_all_temps(1050, 1050, 1000, 1500);
        collector().start();
        drain_async_updates();
        collector().enable_fallbacks();
        tick_fallbacks();
        send_gcode_response("BED_MESH_CALIBRATE");
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);

        set_all_temps(1050, 1050, 1100, 1500);
        tick_fallbacks();
        set_all_temps(1050, 1050, 1200, 1500);
        tick_fallbacks();
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    }
}

/**
 * @brief Replay a silent Voron V0 PRINT_START through the generic profile
 *
 * From a 2026-10 capture: G28 with both heaters off, SET_DISPLAY_TEXT
 * "Bed: 90c", a move to the bed centre, M190 S90 (30C to 90C in about 5.5
 * minutes), SET_DISPLAY_TEXT "Hotend: 270c", M109 S270 (32C to 270C in 54s),
 * SKEW_PROFILE LOAD, a KAMP LINE_PURGE, then layer 1. Nothing is narrated to
 * the console beyond Klipper's once-a-second heater wait reports, and there is
 * no bed mesh. Heater readings are linear between the capture's stamps, sent
 * once a second the way Moonraker forwards them; the collector's timer runs
 * every 5s. Second 0 is 22:48:15.
 */
class SilentVoronReplayFixture : public PrintStartCollectorHeaterFixture {
  public:
    struct Snapshot {
        PrintStartPhase phase{PrintStartPhase::IDLE};
        int remaining{0};
        int progress{0};
    };

    static constexpr int kBedTargetS = 15;    // 22:48:30
    static constexpr int kBedAtTargetS = 350; // 22:54:05
    static constexpr int kExtTargetS = 352;   // 22:54:07
    static constexpr int kExtAtTargetS = 406; // 22:55:01
    static constexpr int kPurgeStartS = 407;  // 22:55:02
    static constexpr int kFirstLayerS = 415;  // 22:55:10

    SilentVoronReplayFixture() {
        ThermalRateManager::instance().reset();
        // A V0's 120mm bed reads as a small bed to the size guess.
        ThermalRateManager::instance().apply_archetype_defaults(120.0f, "Voron 0.2");
    }

    ~SilentVoronReplayFixture() override {
        ThermalRateManager::instance().reset();
    }

    void settle() {
        drain_async_updates();
        drain_async_updates();
    }

    int remaining() {
        return lv_subject_get_int(state().print_state().get_preprint_remaining_subject());
    }

    void set_homed(const char* axes) {
        lv_subject_set_string(state().motion_state().get_homed_axes_subject(), axes);
        // The homed_axes observer runs the fallback check on every change.
        tick_fallbacks();
    }

    void display(const std::string& message) {
        client().dispatch_status_update({{"display_status", {{"message", message}}}});
        settle();
    }

    /// Runs the capture to layer 1 and returns what the panel showed each second.
    std::vector<Snapshot> replay() {
        std::vector<Snapshot> shown(kFirstLayerS + 1);
        const auto lerp = [](int t, int t0, int t1, double v0, double v1) {
            if (t <= t0) {
                return v0;
            }
            if (t >= t1) {
                return v1;
            }
            return v0 + (v1 - v0) * (t - t0) / static_cast<double>(t1 - t0);
        };

        lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "");
        set_all_temps(300, 0, 320, 0);
        collector().start();
        collector().enable_fallbacks();
        collector().note_current_layer(0);
        settle();

        for (int t = 0; t <= kFirstLayerS; ++t) {
            if (t > 0) {
                clock_.advance(std::chrono::seconds(1));
            }
            const double bed = lerp(t, kBedTargetS, kBedAtTargetS, 30.0, 90.0);
            const double ext = lerp(t, kExtTargetS, kExtAtTargetS, 32.0, 270.0);
            const int bed_target = t >= kBedTargetS ? 90 : 0;
            const int ext_target = t >= kExtTargetS ? 270 : 0;

            if (t == 3) {
                set_homed("xy");
            } else if (t == 5) {
                set_homed("xyz");
            } else if (t == 12) {
                display("Bed: 90c");
            } else if (t == kExtTargetS - 1) {
                display("Hotend: 270c");
            }

            set_all_temps(static_cast<int>(std::lround(bed * 10)), bed_target * 10,
                          static_cast<int>(std::lround(ext * 10)), ext_target * 10);
            client().dispatch_status_update(
                {{"heater_bed", {{"temperature", bed}, {"target", bed_target}}},
                 {"extruder", {{"temperature", ext}, {"target", ext_target}}}});
            const bool bed_wait = t >= kBedTargetS && t <= kBedAtTargetS;
            const bool ext_wait = t >= kExtTargetS && t <= kExtAtTargetS;
            if (bed_wait || ext_wait) {
                char report[64];
                std::snprintf(report, sizeof(report), "B:%.1f /%d.0 T0:%.1f /%d.0", bed, bed_target,
                              ext, ext_target);
                send_gcode_response(report);
            }
            if (t >= kPurgeStartS && t < kFirstLayerS) {
                client().dispatch_status_update(
                    {{"motion_report",
                      {{"live_extruder_velocity", 2.5}, {"live_velocity", 50.0}}}});
            } else if (t == kFirstLayerS) {
                client().dispatch_status_update(
                    {{"motion_report", {{"live_extruder_velocity", 0.0}}}});
            }
            settle();

            // The heater-target observers run the fallback check on a new target.
            if (t == kBedTargetS || t == kExtTargetS) {
                tick_fallbacks();
            }
            if (t % 5 == 0) {
                PrintStartCollectorTestAccess::run_eta_update(collector());
                tick_fallbacks();
            }

            if (t == kFirstLayerS) {
                collector().note_current_layer(1);
                collector().complete_from_external_signal("first layer");
                settle();
            }
            shown[t] = {
                get_current_phase(), remaining(),
                lv_subject_get_int(state().print_state().get_print_start_progress_subject())};
        }
        return shown;
    }

  protected:
    // The Voron 0.2 database defaults a first print reads, and no saved history.
    PreprintConfigScope config_{"Voron 0.2"};
    helix::sim::SimulatedClock::ManualScope clock_{helix::sim::SimSpeed::of(1.0)};
};

TEST_CASE_METHOD(SilentVoronReplayFixture,
                 "PrintStartCollector: silent Voron V0 start shows its steps and learns its length",
                 "[print][collector][preprint][silent_voron][integration]") {
    const auto shown = replay();

    // A cold G28 runs before either heater has a target.
    CHECK(shown[3].phase == PrintStartPhase::HOMING);
    // SET_DISPLAY_TEXT names the bed heat before M190 sets its target.
    CHECK(shown[13].phase == PrintStartPhase::HEATING_BED);

    // At 22:51 the bed has about 3 minutes left and the nozzle another minute:
    // the countdown follows the bed's measured rate, not the size guess.
    const int actual_remaining_at_165 = kFirstLayerS - 165;
    CHECK(shown[165].phase == PrintStartPhase::HEATING_BED);
    CHECK(shown[165].remaining >= actual_remaining_at_165 * 9 / 10);
    CHECK(shown[165].remaining <= actual_remaining_at_165 * 3 / 2);

    CHECK(shown[kExtTargetS - 1].phase == PrintStartPhase::HEATING_NOZZLE);

    // Once the nozzle is at temperature only the purge is left, and the bar
    // credits the mesh and cleaning this macro never ran.
    CHECK(shown[kPurgeStartS + 3].phase == PrintStartPhase::PURGING);
    CHECK(shown[kPurgeStartS + 3].remaining <= 15);
    CHECK(shown[kPurgeStartS + 3].progress >= 90);

    REQUIRE(shown[kFirstLayerS].phase == PrintStartPhase::COMPLETE);

    // The finished start is history, and the bed's measured rate is saved.
    const auto entries = helix::PreprintPredictor::load_entries_from_config();
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].total_seconds == kFirstLayerS);
    helix::Config* cfg = helix::Config::get_instance();
    CHECK(cfg->get<float>("/thermal/rates/heater_bed/heat_rate", 0.0f) ==
          Catch::Approx(5.6f).margin(0.6f));

    // The next print opens on that history: about 7 minutes.
    collector().stop();
    settle();
    set_all_temps(300, 0, 320, 0);
    collector().start();
    settle();
    PrintStartCollectorTestAccess::run_eta_update(collector());
    settle();
    CHECK(PrintStartCollectorTestAccess::get_predicted_total(collector()) ==
          Catch::Approx(kFirstLayerS).margin(10));
    CHECK(remaining() >= 6 * 60);
}

TEST_CASE_METHOD(SilentVoronReplayFixture,
                 "PrintStartCollector: a start that only heats saves its length and heating rate",
                 "[print][collector][preprint][silent_voron][thermal_rate]") {
    // Already homed, no narration: the bed heat is the only phase seen.
    lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "xyz");
    set_all_temps(300, 900, 320, 0);
    collector().start();
    collector().enable_fallbacks();
    settle();
    for (int t = 5; t <= 300; t += 5) {
        clock_.advance(std::chrono::seconds(5));
        set_all_temps(300 + t * 2, 900, 320, 0); // 5 s/C, at 90C by 300s
        tick_fallbacks();
        PrintStartCollectorTestAccess::run_eta_update(collector());
        settle();
    }
    REQUIRE(get_current_phase() == PrintStartPhase::HEATING_BED);
    collector().complete_from_external_signal("first layer");
    settle();

    const auto entries = helix::PreprintPredictor::load_entries_from_config();
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].total_seconds == 300);
    CHECK(entries[0].phase_durations.empty());
    helix::Config* cfg = helix::Config::get_instance();
    CHECK(cfg->get<float>("/thermal/rates/heater_bed/heat_rate", 0.0f) ==
          Catch::Approx(5.0f).margin(0.5f));
}

TEST_CASE_METHOD(SilentVoronReplayFixture,
                 "PrintStartCollector: the history entry records the phases its start skipped",
                 "[print][collector][preprint][silent_voron]") {
    const int mesh = static_cast<int>(PrintStartPhase::BED_MESH);
    const auto run = [&](const std::optional<helix::PreprintPhaseOverrides>& told) {
        set_all_temps(300, 900, 320, 0);
        collector().start();
        collector().enable_fallbacks();
        if (told) {
            collector().note_phase_overrides(*told);
        }
        settle();
        clock_.advance(std::chrono::seconds(60));
        tick_fallbacks();
        settle();
        collector().complete_from_external_signal("first layer");
        settle();
        collector().stop();
        settle();
    };

    run(helix::PreprintPhaseOverrides{{mesh, false},
                                      {static_cast<int>(PrintStartPhase::QGL), true}});
    run(std::nullopt); // a start nothing told: the last run's list does not carry over

    const auto entries = helix::PreprintPredictor::load_entries_from_config();
    REQUIRE(entries.size() == 2);
    REQUIRE(entries[0].skipped_phases.has_value());
    CHECK(*entries[0].skipped_phases == std::set<int>{mesh});
    CHECK_FALSE(entries[1].skipped_phases.has_value());
}

// Leveling still to come keeps its share of the history, whatever ran before it.
TEST_CASE_METHOD(SilentVoronReplayFixture,
                 "PrintStartCollector: a step before leveling does not take leveling's time",
                 "[print][collector][preprint][silent_voron][eta]") {
    const auto start = [this](int total, std::map<int, int> durations) {
        helix::PreprintEntry past;
        past.total_seconds = total;
        past.timestamp = 1;
        past.phase_durations = std::move(durations);
        past.temp_bucket = 2;
        past.window = helix::PreprintWindow::PrinterEdge;
        helix::PreprintPredictor::append_to_config(past);

        lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "xyz");
        set_all_temps(600, 600, 2000, 2000);
        collector().start();
        collector().enable_fallbacks();
        settle();
    };
    const auto tick = [this] {
        clock_.advance(std::chrono::seconds(5));
        PrintStartCollectorTestAccess::run_eta_update(collector());
        tick_fallbacks();
    };
    const int z_tilt = static_cast<int>(PrintStartPhase::Z_TILT);
    const int purging = static_cast<int>(PrintStartPhase::PURGING);

    // K1, K2, QIDI and AD5M macros clean the nozzle before they level, the reverse of the
    // phase enum.
    SECTION("a clean") {
        start(180, {{static_cast<int>(PrintStartPhase::CLEANING), 30}, {z_tilt, 120}});
        const auto progress = [this] {
            return lv_subject_get_int(state().print_state().get_print_start_progress_subject());
        };
        send_gcode_response("CLEAN_NOZZLE");
        for (int t = 5; t <= 25; t += 5) {
            tick();
        }
        const int cleaning_remaining = remaining();
        const int cleaning_progress = progress();

        clock_.advance(std::chrono::seconds(5));
        send_gcode_response("Z_TILT_ADJUST");
        PrintStartCollectorTestAccess::run_eta_update(collector());
        settle();
        CHECK(remaining() <= cleaning_remaining);

        for (int t = 35; t <= 90; t += 5) {
            tick();
        }
        CHECK(progress() > cleaning_progress);
    }
    SECTION("an early purge line, then a silent level") {
        start(200,
              {{z_tilt, 60}, {static_cast<int>(PrintStartPhase::BED_MESH), 90}, {purging, 10}});
        client().dispatch_status_update(
            {{"motion_report", {{"live_extruder_velocity", 2.5}, {"live_velocity", 50.0}}}});
        settle();
        REQUIRE(get_current_phase() == PrintStartPhase::PURGING);
        client().dispatch_status_update({{"motion_report", {{"live_extruder_velocity", 0.0}}}});

        for (int t = 5; t <= 60; t += 5) {
            tick();
        }
        const int leveling_remaining = remaining();
        CHECK(leveling_remaining > 0);

        send_gcode_response("Z_TILT_ADJUST");
        tick();
        CHECK(remaining() <= leveling_remaining);
    }
}

TEST_CASE_METHOD(SilentVoronReplayFixture,
                 "PrintStartCollector: extrusion before the nozzle is hot is not the purge",
                 "[print][collector][preprint][silent_voron][purge]") {
    lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "xyz");
    set_all_temps(900, 900, 1500, 2700);
    collector().start();
    collector().enable_fallbacks();
    settle();
    tick_fallbacks();

    // Extrusion while the nozzle climbs.
    client().dispatch_status_update(
        {{"motion_report", {{"live_extruder_velocity", 2.5}, {"live_velocity", 50.0}}}});
    settle();
    CHECK(get_current_phase() != PrintStartPhase::PURGING);

    // The same extrusion once both heaters are at target is the prime line,
    // read from the heater frames without waiting for a tick.
    client().dispatch_status_update({{"extruder", {{"temperature", 269.5}, {"target", 270.0}}}});
    client().dispatch_status_update(
        {{"motion_report", {{"live_extruder_velocity", 2.5}, {"live_velocity", 50.0}}}});
    settle();
    CHECK(get_current_phase() == PrintStartPhase::PURGING);
}

TEST_CASE_METHOD(SilentVoronReplayFixture,
                 "PrintStartCollector: a bed target the start-up seed missed still gates the purge",
                 "[print][collector][preprint][silent_voron][purge]") {
    lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "xyz");
    set_all_temps(300, 0, 2700, 2700);
    collector().start();
    collector().enable_fallbacks();
    settle();

    // M140's target frame came before start(); its subject update lands
    // after the seed, and Klipper does not send the target again.
    set_all_temps(300, 900, 2700, 2700);
    tick_fallbacks();
    client().dispatch_status_update(
        {{"motion_report", {{"live_extruder_velocity", 2.5}, {"live_velocity", 50.0}}}});
    settle();
    CHECK(get_current_phase() != PrintStartPhase::PURGING);
}

// Gantry leveling / Z tilt from configured probe points
//
// Klipper echoes nothing a START_PRINT macro runs, so QUAD_GANTRY_LEVEL and
// Z_TILT_ADJUST never reach the console by name. Their "probe at X,Y" lines
// and the toolhead position do, at the XY points [quad_gantry_level] /
// [z_tilt] configure. tests/fixtures/voron24_qgl_mesh_console.txt is a Voron
// 2.4's console from Moonraker's gcode_store ("HH:MM:SS line", continuation
// lines untimed): three QGL passes over four corners, then a 7x7 mesh offset
// 25mm in Y by the probe. The replay carries no display text at all.

namespace {

class LevelingPointsFixture : public PrintStartCollectorHeaterFixture {
  public:
    struct Line {
        int s;
        std::string text;
    };

    void configure(const char* settings) {
        helix::PrinterDiscovery hw;
        hw.parse_leveling_probe_points(nlohmann::json::parse(settings));
        REQUIRE_FALSE(hw.leveling_probe_points().empty());
        state().set_hardware(hw);
        drain_async_updates();
    }

    void configure_voron24() {
        configure(
            R"({"quad_gantry_level":{"points":[[25.0,25.0],[25.0,275.0],[275.0,275.0],[275.0,25.0]]}})");
    }

    static std::vector<Line> load_capture() {
        const std::string path = collector_fixture_dir() + "voron24_qgl_mesh_console.txt";
        std::ifstream f(path);
        INFO("fixture: " << path);
        REQUIRE(f.is_open());
        std::vector<Line> lines;
        for (std::string raw; std::getline(f, raw);) {
            int h = 0, m = 0, s = 0;
            if (std::sscanf(raw.c_str(), "%d:%d:%d ", &h, &m, &s) == 3 && raw.size() > 9 &&
                raw[2] == ':') {
                lines.push_back({h * 3600 + m * 60 + s, raw.substr(9)});
            } else {
                REQUIRE_FALSE(lines.empty());
                lines.back().text += "\n" + raw;
            }
        }
        return lines;
    }

    /// Replays lines at their real spacing; `at` runs after each line.
    template <typename Fn> void replay(const std::vector<Line>& lines, Fn at) {
        int now = lines.front().s;
        for (const Line& line : lines) {
            clock_.advance(std::chrono::seconds(line.s - now));
            now = line.s;
            send_gcode_response(line.text);
            at(line);
        }
    }

    helix::sim::SimulatedClock::ManualScope clock_{helix::sim::SimSpeed::of(1.0)};
};

constexpr int at_time(int h, int m, int s) {
    return h * 3600 + m * 60 + s;
}

} // namespace

TEST_CASE_METHOD(LevelingPointsFixture,
                 "Leveling points: a silent Voron 2.4 QGL shows from its first corner probe, and "
                 "the mesh after it counts only mesh points",
                 "[print][collector][voron][leveling]") {
    configure_voron24();
    collector().start();
    drain_async_updates();

    const auto lines = load_capture();
    REQUIRE(lines.size() > 200);
    bool saw_first_probe = false;
    bool saw_qgl_passes_end = false;
    replay(lines, [&](const Line& line) {
        if (line.s == at_time(20, 1, 54) && !saw_first_probe) {
            saw_first_probe = true;
            CHECK(get_current_phase() == PrintStartPhase::QGL);
        }
        if (line.s < at_time(20, 1, 54)) {
            CHECK(get_current_phase() == PrintStartPhase::INITIALIZING);
        }
        if (line.s == at_time(20, 2, 49) && line.text.find("Retries: 2/5") != std::string::npos) {
            saw_qgl_passes_end = true;
            CHECK(get_current_phase() == PrintStartPhase::QGL);
        }
    });
    REQUIRE(saw_first_probe);
    REQUIRE(saw_qgl_passes_end);

    // 49 mesh points: the 4 corners probed by QGL are not among them.
    CHECK(get_current_phase() == PrintStartPhase::BED_MESH);
    CHECK(PrintStartCollectorTestAccess::get_mesh_probe_current(collector()) == 49);
    // The adaptive mesh lines start the mesh under the profile's own label.
    CHECK(get_current_message().rfind("Probing Bed Mesh (49/49", 0) == 0);
}

TEST_CASE_METHOD(LevelingPointsFixture, "Leveling points: a three-point Z tilt shows Z_TILT",
                 "[print][collector][voron][leveling]") {
    configure(R"({"z_tilt":{"points":[[-50.0,18.0],[150.0,348.0],[350.0,18.0]]}})");
    collector().start();
    drain_async_updates();

    // Z_TILT_ADJUST's console at the 2.4 capture's spacing: three samples
    // a second apart per point, three seconds between points, two passes.
    std::vector<Line> lines;
    int t = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& [x, y] : {std::pair{-50.0, 18.0}, {150.0, 348.0}, {350.0, 18.0}}) {
            for (int sample = 0; sample < 3; ++sample) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "// probe at %.3f,%.3f is z=%.6f", x, y,
                              0.1 * sample);
                lines.push_back({t, buf});
                t += 1;
            }
            t += 2;
        }
        lines.push_back({t, "// Making the following Z adjustments:\n// stepper_z = 0.011224"});
        lines.push_back({t, "// Retries: " + std::to_string(pass) +
                                "/5 Probed points range: "
                                "0.010000 tolerance: 0.010000"});
        t += 3;
    }
    bool first = true;
    replay(lines, [&](const Line&) {
        if (first) {
            first = false;
            CHECK(get_current_phase() == PrintStartPhase::Z_TILT);
        }
    });
    CHECK(get_current_phase() == PrintStartPhase::Z_TILT);
}

TEST_CASE_METHOD(LevelingPointsFixture,
                 "Leveling points: toolhead descents at two corners show QGL with no console",
                 "[print][collector][voron][leveling]") {
    // Two geometries: a 350 at 10mm travel probing to -1.1, and a 250 at
    // 5mm travel probing to +0.4.
    double a_x = 25, a_y = 25, b_x = 25, b_y = 275, travel = 10, trigger = -1.1, lift = 2;
    SECTION("350mm bed") {
        configure_voron24();
    }
    SECTION("250mm bed") {
        configure(R"({"quad_gantry_level":{"points":[[30,15],[30,205],[220,205],[220,15]]}})");
        a_x = 220, a_y = 205, b_x = 220, b_y = 15, travel = 5, trigger = 0.4, lift = 1.5;
    }
    collector().start();
    drain_async_updates();

    // The QGL tour as toolhead.position reports it: travel at 10mm, probe
    // down to the trigger, retract; about a second per touch.
    const auto touch = [&](double x, double y) {
        collector().note_position_sample(x, y, travel);
        drain_async_updates();
        clock_.advance(std::chrono::seconds(1));
        collector().note_position_sample(x, y, trigger);
        drain_async_updates();
        clock_.advance(std::chrono::seconds(1));
        collector().note_position_sample(x, y, lift);
        drain_async_updates();
        clock_.advance(std::chrono::seconds(2));
    };
    touch(a_x, a_y);
    CHECK(get_current_phase() == PrintStartPhase::INITIALIZING);
    touch(b_x, b_y);
    CHECK(get_current_phase() == PrintStartPhase::QGL);
}

// Stationary purges (blob/poop, waste chute) from motion alone
//
// The head holds still and the extruder runs forward without a break: Z climbs
// for a blob, stays put over a chute. Samples reach the collector as the app
// delivers them: the motion_report frame on the WebSocket path and the
// position/velocity subjects on the main thread, where the collector's
// observers and its 5s ETA tick sample them.

namespace {

class PurgeShapeFixture : public PrintStartCollectorHeaterFixture {
  public:
    void start_hot() {
        set_all_temps(1000, 1000, 2600, 2600);
        collector().start();
        drain_async_updates();
        client().dispatch_status_update(
            {{"heater_bed", {{"temperature", 100.0}, {"target", 100.0}}},
             {"extruder", {{"temperature", 260.0}, {"target", 260.0}}}});
        drain_async_updates();
        send_gcode_response("BED_MESH_CALIBRATE");
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    }

    void head(double x, double y, double z) {
        auto& m = state().motion_state();
        lv_subject_set_int(m.get_position_x_subject(), static_cast<int>(std::lround(x * 100)));
        lv_subject_set_int(m.get_position_y_subject(), static_cast<int>(std::lround(y * 100)));
        lv_subject_set_int(m.get_position_z_subject(), static_cast<int>(std::lround(z * 100)));
        collector().check_purge_shape(); // the position observers
        drain_async_updates();
    }

    /// Klipper reports both speeds in one motion_report; `head_mm_s` is the toolhead's.
    void extruder(double mm_s, double head_mm_s = 0.0) {
        client().dispatch_status_update(
            {{"motion_report", {{"live_extruder_velocity", mm_s}, {"live_velocity", head_mm_s}}}});
        lv_subject_set_int(state().motion_state().get_live_extruder_velocity_subject(),
                           static_cast<int>(mm_s * 100));
        collector().check_purge_shape(); // the extruder-velocity observer
        drain_async_updates();
    }

    void wait(int ms) {
        clock_.advance(std::chrono::milliseconds(ms));
    }

    void eta_tick() {
        wait(5000);
        collector().check_purge_shape();
        drain_async_updates();
    }

    helix::sim::SimulatedClock::ManualScope clock_{helix::sim::SimSpeed::of(1.0)};
};

} // namespace

TEST_CASE_METHOD(PurgeShapeFixture, "Purge shape: continuous flow over a chute shows PURGING",
                 "[print][collector][voron][purge]") {
    const double x = 150, y = 355, z = 10; // a rear chute
    start_hot();
    head(x, y, z);
    extruder(4.0);
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    eta_tick(); // nothing moves, so only the timer samples it
    CHECK(get_current_phase() == PrintStartPhase::PURGING);
}

// K2 nozzle clear owns its own purge
//
// With the bed-mesh pre-print option on, a K2 heats the bed to print
// temperature and the nozzle to 140, runs NOZZLE_CLEAR (prtouch_v3), homes Z,
// meshes, and only then heats to print temperature and purges. NOZZLE_CLEAR
// parks at the CFS extrude position and pushes filament to check flow before
// it wipes, so its BOX_GO_TO_EXTRUDE_POS echo and its stationary extrusion
// look exactly like the real purge.

namespace {

class K2NozzleClearFixture : public PurgeShapeFixture {
  public:
    K2NozzleClearFixture() {
        auto profile = PrintStartProfile::load("creality_k2");
        REQUIRE(profile != nullptr);
        REQUIRE(profile->name().find("K2") != std::string::npos);
        collector().set_profile(std::move(profile));
    }

    /// Bed at print temperature, nozzle at the mesh's 140.
    void start_mesh_heated() {
        set_all_temps(600, 600, 1400, 1400);
        collector().start();
        drain_async_updates();
        collector().enable_fallbacks();
        client().dispatch_status_update(
            {{"heater_bed", {{"temperature", 60.0}, {"target", 60.0}}},
             {"extruder", {{"temperature", 140.0}, {"target", 140.0}}}});
        drain_async_updates();
    }

    /// The clear's flow check over the chute: the head holds still while the
    /// extruder pushes forward for longer than a purge needs to show.
    void flow_check_at_chute() {
        head(133, 378, 10);
        extruder(4.0);
        eta_tick();
        extruder(0.0);
    }
};

} // namespace

TEST_CASE_METHOD(K2NozzleClearFixture,
                 "K2: the nozzle clear's purge position and flow check are not the purge",
                 "[print][collector][k2][purge]") {
    start_mesh_heated();

    send_gcode_response("// [NOZZLE_CLEAR] START NOZZLE_CLEAR COUNT:0");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);

    SECTION("echoed park at the extrude position") {
        send_gcode_response("// [GCODE]BOX_GO_TO_EXTRUDE_POS");
    }
    SECTION("silent flow check over the chute") {
        flow_check_at_chute();
    }
    SECTION("box extrude progress") {
        send_gcode_response("// num: 0, velocity: 575.000000, percent 1.000000");
    }
    SECTION("the clear heats for its wipe in between") {
        send_gcode_response("// [GCODE]TEMPERATURE_WAIT SENSOR=extruder MINIMUM=175 MAXIMUM=185");
        send_gcode_response("// [GCODE]BOX_GO_TO_EXTRUDE_POS");
        flow_check_at_chute();
    }
    CHECK(get_current_phase() != PrintStartPhase::PURGING);
    send_gcode_response("// [NOZZLE_CLEAR] FINISH NOZZLE_CLEAR");

    // NEXT_HOMEZ_NACCU + G28 Z, then the mesh.
    send_gcode_response("// [DEBUG]_handle_home_rails_begin");
    REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    send_gcode_response("// exist_points[81], config_points[81]");
    REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);

    // START_PRINT: print temperatures, then the real purge position.
    send_gcode_response("// [GCODE]BOX_GO_TO_EXTRUDE_POS");
    CHECK(get_current_phase() == PrintStartPhase::PURGING);

    // The checklist reads clean, homing, mesh, then the purge running now.
    const auto in = collector().checklist_input();
    CHECK(in.current == PrintStartPhase::PURGING);
    const auto& done = in.done_in_order;
    const auto at = [&](PrintStartPhase p) { return std::find(done.begin(), done.end(), p); };
    CHECK(at(PrintStartPhase::PURGING) == done.end());
    REQUIRE(at(PrintStartPhase::CLEANING) != done.end());
    REQUIRE(at(PrintStartPhase::HOMING) != done.end());
    REQUIRE(at(PrintStartPhase::BED_MESH) != done.end());
    CHECK(at(PrintStartPhase::CLEANING) < at(PrintStartPhase::HOMING));
    CHECK(at(PrintStartPhase::HOMING) < at(PrintStartPhase::BED_MESH));
}

TEST_CASE_METHOD(K2NozzleClearFixture, "K2: the next step ends the clear's hold on purge",
                 "[print][collector][k2][purge]") {
    start_mesh_heated();
    send_gcode_response("// [NOZZLE_CLEAR] START NOZZLE_CLEAR COUNT:0");
    SECTION("homing, with no finish line") {
        // START_PRINT without the mesh option: G28 Z, then the purge position.
        send_gcode_response("// [DEBUG]_handle_home_rails_begin");
        REQUIRE(get_current_phase() == PrintStartPhase::HOMING);
    }
    SECTION("a mesh entered from its probe lines alone") {
        for (int i = 0; i < 6; ++i) {
            char line[128];
            std::snprintf(line, sizeof(line), "// probe at %.3f,50.000 is z=-0.031000",
                          20.0 + i * 30.0);
            send_gcode_response(line);
        }
        drain_async_updates();
        REQUIRE(get_current_phase() == PrintStartPhase::BED_MESH);
    }
    flow_check_at_chute();
    CHECK(get_current_phase() == PrintStartPhase::PURGING);
}

TEST_CASE_METHOD(K2NozzleClearFixture, "K2: a clear left running does not outlive its run",
                 "[print][collector][k2][purge]") {
    start_mesh_heated();
    send_gcode_response("// [NOZZLE_CLEAR] START NOZZLE_CLEAR COUNT:0");
    REQUIRE(get_current_phase() == PrintStartPhase::CLEANING);
    SECTION("reset") {
        collector().reset();
        drain_async_updates();
    }
    SECTION("a new start") {
        collector().stop();
        start_mesh_heated();
    }
    REQUIRE(get_current_phase() != PrintStartPhase::CLEANING);
    flow_check_at_chute();
    CHECK(get_current_phase() == PrintStartPhase::PURGING);
}

// checklist_input

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "checklist_input of a new print lists none of the last print's phases",
                 "[print][collector][checklist_input]") {
    collector().start();
    collector().enable_fallbacks();
    send_gcode_response("G28");
    send_gcode_response("QUAD_GANTRY_LEVEL");
    send_gcode_response("BED_MESH_CALIBRATE");
    REQUIRE(collector().checklist_input().done_in_order.size() == 2);
    collector().stop();

    collector().start();

    CHECK(collector().checklist_input().done_in_order.empty());
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "checklist_input takes expected order from the start block",
                 "[print][collector][checklist_input]") {
    collector().start();
    PrintStartCollectorTestAccess::set_start_block_steps(
        collector(), {{100, helix::StartBlockStepKind::HomeAxes, true, "G28"},
                      {200, helix::StartBlockStepKind::TiltZ, true, "Z_TILT_ADJUST"},
                      {300, helix::StartBlockStepKind::BedMesh, true, "BED_MESH_CALIBRATE"}});
    // The macro analysis is only the fallback.
    helix::PrintStartAnalysis analysis;
    analysis.operations.push_back({"QUAD_GANTRY_LEVEL", helix::OperationCategory::QGL});
    collector().set_macro_analysis(analysis);

    auto in = collector().checklist_input();
    REQUIRE(in.expected_order.size() == 3);
    CHECK(in.expected_order[0] == PrintStartPhase::HOMING);
    CHECK(in.expected_order[1] == PrintStartPhase::Z_TILT);
    CHECK(in.expected_order[2] == PrintStartPhase::BED_MESH);
}

TEST_CASE_METHOD(PrintStartCollectorHeaterFixture,
                 "Oversized console lines are not scanned by the phase patterns",
                 "[print][collector][oversized-line]") {
    collector().start();
    drain_async_updates();
    drain_async_updates();

    const std::string completion = "Print started";

    SECTION("A firmware trace line longer than the limit is ignored") {
        std::string line = completion + " // [PRES_TIME_CH0_FTR][";
        while (line.size() <= 256) {
            line += "-0.0475, ";
        }
        PrintStartCollectorTestAccess::on_gcode_response(
            collector(), {{"method", "notify_gcode_response"}, {"params", {line}}});
        drain_async_updates();
        drain_async_updates();
        REQUIRE(get_current_phase() != PrintStartPhase::COMPLETE);
    }

    SECTION("A line at the limit is still scanned") {
        std::string line = completion;
        line.resize(256, ' ');
        PrintStartCollectorTestAccess::on_gcode_response(
            collector(), {{"method", "notify_gcode_response"}, {"params", {line}}});
        drain_async_updates();
        drain_async_updates();
        REQUIRE(get_current_phase() == PrintStartPhase::COMPLETE);
    }
}
