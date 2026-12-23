// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_print_lifecycle_state.cpp
 * @brief Unit tests for PrintLifecycleState — pure-logic state machine (no LVGL)
 */

#include "print_lifecycle_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

class PrintLifecycleStateTestAccess {
  public:
    static void set_state(PrintLifecycleState& s, PrintState state) {
        s.current_state_ = state;
    }
    static void set_progress(PrintLifecycleState& s, int p) {
        s.current_progress_ = p;
    }
    static void set_layers(PrintLifecycleState& s, int cur, int total) {
        s.current_layer_ = cur;
        s.total_layers_ = total;
    }
    static void set_elapsed(PrintLifecycleState& s, int secs) {
        s.elapsed_seconds_ = secs;
    }
    static void set_remaining(PrintLifecycleState& s, int secs) {
        s.remaining_seconds_ = secs;
    }
    static void set_gcode_loaded(PrintLifecycleState& s, bool loaded) {
        s.gcode_loaded_ = loaded;
    }
};

using TA = PrintLifecycleStateTestAccess;

namespace {
struct Ending {
    PrintJobState job;
    PrintOutcome outcome;
    int progress, layer; // what the display is left showing
};
// A print canceled or failed at 42%, layer 37 of 100.
const Ending kEndings[] = {{PrintJobState::COMPLETE, PrintOutcome::COMPLETE, 100, 100},
                           {PrintJobState::CANCELLED, PrintOutcome::CANCELLED, 42, 37},
                           {PrintJobState::ERROR, PrintOutcome::ERROR, 42, 37}};
} // namespace

// Moonraker's zeros arrive in the same batch as the end of a print, before and after STANDBY.
TEST_CASE("a finished print keeps its display until the next one", "[lifecycle][race][viewer]") {
    for (const Ending& end : kEndings) {
        CAPTURE(static_cast<int>(end.job));
        PrintLifecycleState sm;
        TA::set_state(sm, PrintState::Printing);
        TA::set_progress(sm, 42);
        TA::set_layers(sm, 37, 100);
        TA::set_elapsed(sm, 3600);
        TA::set_remaining(sm, 600);
        TA::set_gcode_loaded(sm, true);

        auto result = sm.on_job_state_changed(end.job, end.outcome);
        CHECK_FALSE(result.print_ended);
        CHECK(result.should_show_viewer);
        CHECK(sm.gcode_loaded());
        if (end.job == PrintJobState::COMPLETE) {
            CHECK(sm.remaining_seconds() == 0);
        }
        CHECK_FALSE(sm.on_job_state_changed(end.job, end.outcome).state_changed);

        for (const bool idle : {false, true}) {
            CAPTURE(idle);
            if (idle) {
                auto ended = sm.on_job_state_changed(PrintJobState::STANDBY, PrintOutcome::NONE);
                CHECK(ended.print_ended);
                CHECK_FALSE(sm.gcode_loaded());
            }
            CHECK_FALSE(sm.on_progress_changed(0));
            CHECK_FALSE(sm.on_layer_changed(0, 100, true));
            CHECK_FALSE(sm.on_duration_changed(0, PrintOutcome::NONE));
            CHECK_FALSE(sm.on_time_left_changed(0, PrintOutcome::NONE));
            CHECK(sm.progress() == end.progress);
            CHECK(sm.current_layer() == end.layer);
            CHECK(sm.elapsed_seconds() == 3600);
        }
        CHECK(sm.map_current_layer_to_viewer(2900) == end.layer * 29);
    }
}

TEST_CASE("a pre-print phase holds Preparing until it clears", "[lifecycle][preparing]") {
    const std::pair<PrintJobState, PrintState> rows[] = {
        {PrintJobState::PRINTING, PrintState::Printing},
        {PrintJobState::PAUSED, PrintState::Paused},
        {PrintJobState::STANDBY, PrintState::Idle}};
    for (const auto& [job, after] : rows) {
        CAPTURE(static_cast<int>(job));
        PrintLifecycleState sm;
        CHECK(sm.on_start_phase_changed(1, PrintJobState::PRINTING));
        CHECK(sm.state() == PrintState::Preparing);
        // The preprint observer owns the clock while preparing.
        CHECK_FALSE(sm.on_duration_changed(120, PrintOutcome::NONE));
        CHECK(sm.on_start_phase_changed(0, job));
        CHECK(sm.state() == after);
    }
}

TEST_CASE("duration is ignored once the print has an outcome", "[lifecycle][guard]") {
    PrintLifecycleState sm;
    TA::set_state(sm, PrintState::Printing);
    TA::set_elapsed(sm, 500);
    CHECK_FALSE(sm.on_duration_changed(100, PrintOutcome::COMPLETE));
    CHECK(sm.elapsed_seconds() == 500);
}
