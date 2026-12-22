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

TEST_CASE("job state changes and what each asks the panel to do", "[lifecycle][state]") {
    using J = PrintJobState;
    using S = PrintState;
    struct Row {
        S from;
        J job;
        S to;
        bool changed, ended, reset_bar, freeze, cancel_anim, error_anim;
    };
    const Row rows[] = {
        {S::Printing, J::STANDBY, S::Idle, true, true, false, false, false, false},
        {S::Complete, J::STANDBY, S::Idle, true, true, false, false, false, false},
        {S::Cancelled, J::STANDBY, S::Idle, true, true, false, false, false, false},
        {S::Idle, J::PRINTING, S::Printing, true, false, true, false, false, false},
        {S::Paused, J::PRINTING, S::Printing, true, false, false, false, false, false},
        {S::Printing, J::PRINTING, S::Printing, false, false, false, false, false, false},
        {S::Idle, J::PAUSED, S::Paused, true, false, false, false, false, false},
        {S::Printing, J::COMPLETE, S::Complete, true, false, false, true, false, false},
        {S::Printing, J::CANCELLED, S::Cancelled, true, false, false, false, true, false},
        {S::Printing, J::ERROR, S::Error, true, false, false, false, false, true},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.from), static_cast<int>(row.job));
        PrintLifecycleState sm;
        TA::set_state(sm, row.from);
        const auto result = sm.on_job_state_changed(row.job, PrintOutcome::NONE);
        CHECK(sm.state() == row.to);
        CHECK(result.state_changed == row.changed);
        CHECK(result.print_ended == row.ended);
        CHECK(result.should_reset_progress_bar == row.reset_bar);
        CHECK(result.should_freeze_complete == row.freeze);
        CHECK(result.should_animate_cancelled == row.cancel_anim);
        CHECK(result.should_animate_error == row.error_anim);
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

TEST_CASE("the viewer is wanted in every state but Idle", "[lifecycle][viewer]") {
    PrintLifecycleState sm;
    for (PrintState state :
         {PrintState::Idle, PrintState::Preparing, PrintState::Printing, PrintState::Paused,
          PrintState::Complete, PrintState::Cancelled, PrintState::Error}) {
        CAPTURE(static_cast<int>(state));
        TA::set_state(sm, state);
        CHECK(sm.want_viewer() == (state != PrintState::Idle));
    }
}

TEST_CASE("map_current_layer_to_viewer scales the layer to the viewer's count",
          "[lifecycle][viewer]") {
    struct Row {
        int current, total, viewer_layers, expected;
    };
    const Row rows[] = {{60, 240, 2912, 728}, // 60/240 of 2912
                        {42, 0, 2912, 42},    // total unknown
                        {42, 100, 0, 42}};    // viewer has no layers
    for (const Row& row : rows) {
        CAPTURE(row.current, row.total, row.viewer_layers);
        PrintLifecycleState sm;
        TA::set_state(sm, PrintState::Printing);
        TA::set_layers(sm, row.current, row.total);
        CHECK(sm.map_current_layer_to_viewer(row.viewer_layers) == row.expected);
    }
}

TEST_CASE("duration is ignored once the print has an outcome", "[lifecycle][guard]") {
    PrintLifecycleState sm;
    TA::set_state(sm, PrintState::Printing);
    TA::set_elapsed(sm, 500);
    CHECK_FALSE(sm.on_duration_changed(100, PrintOutcome::COMPLETE));
    CHECK(sm.elapsed_seconds() == 500);
}

// A live pre-print phase outranks the job state, since a host-side pre-start block runs while
// print_stats still holds the previous job's state. A pause outranks the phase.
TEST_CASE("derive_print_state maps every job state and phase", "[lifecycle][state][preparing]") {
    using J = PrintJobState;
    using S = PrintState;
    struct Row {
        J job;
        int phase;
        S expected;
    };
    const Row rows[] = {
        {J::STANDBY, 0, S::Idle},        {J::PRINTING, 0, S::Printing},
        {J::PAUSED, 0, S::Paused},       {J::COMPLETE, 0, S::Complete},
        {J::CANCELLED, 0, S::Cancelled}, {J::ERROR, 0, S::Error},
        {J::COMPLETE, 1, S::Preparing},  {J::CANCELLED, 1, S::Preparing},
        {J::STANDBY, 1, S::Preparing},   {J::PRINTING, 3, S::Preparing},
        {J::PAUSED, 1, S::Paused},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.job), row.phase);
        CHECK(derive_print_state(row.job, row.phase) == row.expected);
    }
}
