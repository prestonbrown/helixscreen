// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_print_char.cpp
 * @brief The print domain of PrinterState: job state, outcome, progress, time, phases, preparing
 */

#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;
using json = nlohmann::json;

namespace {

PrinterState& fresh_state() {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    return state;
}

void report(PrinterState& state, const char* job_state) {
    state.update_from_status(json{{"print_stats", {{"state", job_state}}}});
}

void start_phase(PrinterState& state, PrintStartPhase phase, const char* message = "Phase",
                 int progress = 10) {
    state.print_state().set_print_start_state(phase, message, progress);
    helix::ui::UpdateQueue::instance().drain();
}

void reset_phase(PrinterState& state) {
    state.print_state().reset_print_start_state();
    helix::ui::UpdateQueue::instance().drain();
}

int value(lv_subject_t* s) {
    return lv_subject_get_int(s);
}

std::string text(lv_subject_t* s) {
    return lv_subject_get_string(s);
}

} // namespace

// Core State JSON Update Tests

TEST_CASE("Print characterization: core state from JSON", "[characterization][print][update]") {
    struct Row {
        const char* wire;
        PrintJobState expected;
        int active; ///< print_active, or -1 when not checked
    };
    const Row rows[] = {
        {"standby", PrintJobState::STANDBY, 0},
        {"printing", PrintJobState::PRINTING, 1},
        {"paused", PrintJobState::PAUSED, 1},
        {"complete", PrintJobState::COMPLETE, 0},
        {"cancelled", PrintJobState::CANCELLED, 0},
        {"error", PrintJobState::ERROR, 0},
        // The string subject keeps the raw value; the enum falls back to STANDBY.
        {"unknown_state", PrintJobState::STANDBY, -1},
    };
    for (const auto& r : rows) {
        DYNAMIC_SECTION(r.wire) {
            lv_init_safe();
            PrinterState& state = get_printer_state();
            PrinterStateTestAccess::reset(state);
            state.init_subjects(false);

            state.update_from_status(
                json{{"print_stats", {{"state", r.wire}, {"filename", "part.gcode"}}}});

            CHECK(std::string(lv_subject_get_string(
                      state.print_state().get_print_state_subject())) == r.wire);
            CHECK(lv_subject_get_int(state.print_state().get_print_state_enum_subject()) ==
                  static_cast<int>(r.expected));
            CHECK(state.print_state().get_print_job_state() == r.expected);
            CHECK(text(state.print_state().get_print_filename_subject()) == "part.gcode");
            if (r.active >= 0) {
                CHECK(lv_subject_get_int(state.print_state().get_print_active_subject()) ==
                      r.active);
            }
        }
    }
}

TEST_CASE("Print characterization: terminal state persistence",
          "[characterization][print][outcome]") {
    struct Row {
        const char* name;
        std::vector<const char*> states;
        PrintOutcome expected;
    };
    const Row rows[] = {
        {"printing", {"printing"}, PrintOutcome::NONE},
        {"complete", {"printing", "complete"}, PrintOutcome::COMPLETE},
        {"cancelled", {"printing", "cancelled"}, PrintOutcome::CANCELLED},
        {"error", {"printing", "error"}, PrintOutcome::ERROR},
        {"outcome outlasts standby", {"printing", "complete", "standby"}, PrintOutcome::COMPLETE},
        {"a new print clears it",
         {"printing", "complete", "standby", "printing"},
         PrintOutcome::NONE},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterState& state = fresh_state();
        for (const char* job_state : row.states) {
            report(state, job_state);
        }
        CHECK(value(state.print_state().get_print_outcome_subject()) ==
              static_cast<int>(row.expected));
    }

    // AbortManager sets the outcome directly.
    PrinterState& state = fresh_state();
    state.print_state().set_print_outcome(PrintOutcome::CANCELLED);
    CHECK(value(state.print_state().get_print_outcome_subject()) ==
          static_cast<int>(PrintOutcome::CANCELLED));
}

TEST_CASE("Print characterization: terminal state progress guard",
          "[characterization][print][progress][guard]") {
    struct Row {
        double before;
        const char* end_state;
        double after;
        int shown;
    };
    const Row rows[] = {
        {1.0, "complete", 0.0, 100}, // Moonraker zeroes progress after the job
        {0.75, "cancelled", 0.0, 75}, {0.5, "error", 0.0, 50},
        {0.95, "complete", 1.0, 100}, // forward is allowed
        {0.5, "standby", 0.0, 0},     // not terminal, so it may go back
    };
    for (const auto& row : rows) {
        CAPTURE(row.end_state, row.before, row.after);
        PrinterState& state = fresh_state();
        state.update_from_status(json{{"print_stats", {{"state", "printing"}}},
                                      {"virtual_sdcard", {{"progress", row.before}}}});
        report(state, row.end_state);
        state.update_from_status(json{{"virtual_sdcard", {{"progress", row.after}}}});
        CHECK(value(state.print_state().get_print_progress_subject()) == row.shown);
    }
}

// virtual_sdcard.is_active is separate from PrintJobState: a print can be `paused` with
// is_active=false (Snapmaker U1 dirty-bed exception), and RESUME is then a no-op.
TEST_CASE("PrinterPrintState: SD card activity and layers follow status frames",
          "[characterization][print][sdcard][layer]") {
    struct Row {
        const char* name;
        int slicer_total;
        std::vector<json> frames;
        bool sd_active;
        int current_layer;
        int total_layer;
    };
    const Row rows[] = {
        {"nothing reported", 0, {}, false, 0, 0},
        {"SD playback active", 0, {{{"virtual_sdcard", {{"is_active", true}}}}}, true, 0, 0},
        {"SD playback deactivates on pause",
         0,
         {{{"print_stats", {{"state", "printing"}}}, {"virtual_sdcard", {{"is_active", true}}}},
          {{"print_stats", {{"state", "paused"}}}, {"virtual_sdcard", {{"is_active", false}}}}},
         false,
         0,
         0},
        {"an absent is_active keeps the last one",
         0,
         {{{"virtual_sdcard", {{"is_active", true}}}}, {{"virtual_sdcard", {{"progress", 0.5}}}}},
         true,
         0,
         0},
        {"both layers",
         0,
         {{{"print_stats", {{"info", {{"current_layer", 25}, {"total_layer", 100}}}}}}},
         false,
         25,
         100},
        {"total from the file metadata", 200, {}, false, 0, 200},
        {"a null layer is ignored",
         100,
         {{{"print_stats", {{"info", {{"current_layer", 7}}}}}},
          {{"print_stats", {{"info", {{"current_layer", nullptr}}}}}}},
         false,
         7,
         100},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterState& state = fresh_state();
        if (row.slicer_total > 0) {
            state.print_state().set_print_layer_total(row.slicer_total);
            helix::ui::UpdateQueue::instance().drain();
        }
        for (const auto& frame : row.frames) {
            state.update_from_status(frame);
        }
        CHECK(state.print_state().is_sdcard_active() == row.sd_active);
        CHECK(value(state.print_state().get_print_layer_current_subject()) == row.current_layer);
        CHECK(value(state.print_state().get_print_layer_total_subject()) == row.total_layer);
    }
}

// The remaining estimate uses print_duration (extrusion time), never total_duration (wall clock).
TEST_CASE("Print characterization: time tracking from JSON", "[characterization][print][time]") {
    struct Row {
        const char* name;
        double progress; ///< negative: no progress frame
        double print_duration;
        double total_duration;
        int time_left;
    };
    const Row rows[] = {
        {"half done", 0.5, 3600.0, 3600.0, 3600},
        {"done", 1.0, 7200.0, 7200.0, 0},
        {"3% extrapolates without a slicer estimate", 0.03, 360.0, 400.0, 11640},
        {"no progress yet", -1.0, 360.0, 360.0, 0},
        {"preparation time is excluded", 0.07, 30.0, 300.0, 398},
        {"only preparation so far", 0.05, 0.0, 200.0, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterState& state = fresh_state();
        if (row.progress >= 0.0) {
            state.update_from_status(json{{"virtual_sdcard", {{"progress", row.progress}}}});
        }
        state.update_from_status(json{
            {"print_stats",
             {{"print_duration", row.print_duration}, {"total_duration", row.total_duration}}}});
        CHECK(value(state.print_state().get_print_duration_subject()) ==
              static_cast<int>(row.print_duration));
        CHECK(value(state.print_state().get_print_elapsed_subject()) ==
              static_cast<int>(row.total_duration));
        CHECK(value(state.print_state().get_print_time_left_subject()) == row.time_left);
    }
}

TEST_CASE("Print characterization: print start phases", "[characterization][print][phase]") {
    struct Row {
        PrintStartPhase phase;
        const char* message;
        int progress;
        int shown;
    };
    const Row rows[] = {
        {PrintStartPhase::HEATING_BED, "Heating bed...", 30, 30},
        {PrintStartPhase::INITIALIZING, "Starting...", 150, 100},
        {PrintStartPhase::INITIALIZING, "Starting...", -10, 0},
    };
    for (const auto& row : rows) {
        CAPTURE(row.message, row.progress);
        PrinterState& state = fresh_state();
        auto& print = state.print_state();
        report(state, "printing");
        REQUIRE_FALSE(print.is_in_print_start());

        start_phase(state, row.phase, row.message, row.progress);
        CHECK(print.is_in_print_start());
        CHECK(value(print.get_print_start_phase_subject()) == static_cast<int>(row.phase));
        CHECK(text(print.get_print_start_message_subject()) == row.message);
        CHECK(value(print.get_print_start_progress_subject()) == row.shown);

        reset_phase(state);
        CHECK(value(print.get_print_start_phase_subject()) ==
              static_cast<int>(PrintStartPhase::IDLE));
        CHECK(text(print.get_print_start_message_subject()).empty());
        CHECK(value(print.get_print_start_progress_subject()) == 0);
    }
}

// #546: the collector sets the first phase before Moonraker reports "printing".
TEST_CASE("Print characterization: a new print's first phase clears the outcome",
          "[characterization][print][outcome][phase][regression]") {
    struct Row {
        const char* ended;
        const char* before_phase; ///< state reported between the end and the first phase
        PrintOutcome outcome;
    };
    const Row rows[] = {
        {"complete", nullptr, PrintOutcome::COMPLETE},
        {"complete", "printing", PrintOutcome::COMPLETE},
        {"complete", "standby", PrintOutcome::COMPLETE},
        {"cancelled", "standby", PrintOutcome::CANCELLED},
        {"error", "printing", PrintOutcome::ERROR},
    };
    for (const auto& row : rows) {
        CAPTURE(row.ended, row.before_phase);
        PrinterState& state = fresh_state();
        auto& print = state.print_state();
        state.update_from_status(
            json{{"print_stats", {{"state", row.ended}}}, {"virtual_sdcard", {{"progress", 0.4}}}});
        REQUIRE(value(print.get_print_outcome_subject()) == static_cast<int>(row.outcome));
        if (row.before_phase) {
            report(state, row.before_phase);
        }

        start_phase(state, PrintStartPhase::HOMING);
        CHECK(value(print.get_print_start_phase_subject()) ==
              static_cast<int>(PrintStartPhase::HOMING));
        CHECK(value(print.get_print_outcome_subject()) == static_cast<int>(PrintOutcome::NONE));
        CHECK(value(print.get_print_progress_subject()) == 0);

        // The job ending drops the phase.
        report(state, "printing");
        report(state, "complete");
        CHECK(value(print.get_print_start_phase_subject()) ==
              static_cast<int>(PrintStartPhase::IDLE));
    }
}

TEST_CASE("Print characterization: progress shown and can start follow job state and phase",
          "[characterization][print][derived][workflow]") {
    struct Row {
        const char* job_state; ///< nullptr: nothing reported
        PrintStartPhase phase;
        int active;
        int show_progress;
        bool can_start;
    };
    const Row rows[] = {
        {nullptr, PrintStartPhase::IDLE, 0, 0, true},
        {"standby", PrintStartPhase::IDLE, 0, 0, true},
        {"printing", PrintStartPhase::IDLE, 1, 1, false},
        {"paused", PrintStartPhase::IDLE, 1, 1, false},
        {"complete", PrintStartPhase::IDLE, 0, 0, true},
        {"cancelled", PrintStartPhase::IDLE, 0, 0, true},
        {"error", PrintStartPhase::IDLE, 0, 0, true},
        {"printing", PrintStartPhase::HEATING_BED, 1, 0, false},
        {"printing", PrintStartPhase::COMPLETE, 1, 0, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.job_state, static_cast<int>(row.phase));
        PrinterState& state = fresh_state();
        auto& print = state.print_state();
        if (row.job_state) {
            report(state, row.job_state);
        }
        if (row.phase != PrintStartPhase::IDLE) {
            start_phase(state, row.phase);
        }
        CHECK(value(print.get_print_active_subject()) == row.active);
        CHECK(value(print.get_print_show_progress_subject()) == row.show_progress);
        CHECK(print.can_start_new_print() == row.can_start);

        // Leaving the phase shows progress again.
        reset_phase(state);
        CHECK(value(print.get_print_show_progress_subject()) == row.active);
    }
}

TEST_CASE("Print: string observer sees updated enum (issue #125 regression)",
          "[print][observer][regression]") {
    // Issue #125: PrintSelectPanel observes print_state_ (string) but reads
    // print_state_enum_ to decide if Print button should be enabled. If the
    // string subject fires before the enum is updated, can_start_new_print()
    // reads stale PRINTING state and keeps the button disabled permanently.
    PrinterState& state = fresh_state();

    // Start a print
    json printing = {{"print_stats", {{"state", "printing"}}}};
    state.update_from_status(printing);
    REQUIRE(state.print_state().get_print_job_state() == PrintJobState::PRINTING);
    REQUIRE_FALSE(state.print_state().can_start_new_print());

    // Track what the string observer sees when state changes to "complete"
    struct ObserverData {
        PrinterState* state;
        bool can_print_when_observed;
        int enum_value_when_observed;
        int fire_count;
    };
    ObserverData data{&state, false, -1, 0};

    auto observer_cb = [](lv_observer_t* observer, lv_subject_t* /*subject*/) {
        auto* d = static_cast<ObserverData*>(lv_observer_get_user_data(observer));
        d->fire_count++;
        d->can_print_when_observed = d->state->print_state().can_start_new_print();
        d->enum_value_when_observed =
            static_cast<int>(d->state->print_state().get_print_job_state());
    };

    lv_observer_t* observer =
        lv_subject_add_observer(state.print_state().get_print_state_subject(), observer_cb, &data);

    // Initial add notification
    REQUIRE(data.fire_count == 1);

    // Complete the print — the string observer must see COMPLETE enum, not stale PRINTING
    json complete = {{"print_stats", {{"state", "complete"}}}};
    state.update_from_status(complete);

    REQUIRE(data.fire_count >= 2);
    REQUIRE(data.enum_value_when_observed == static_cast<int>(PrintJobState::COMPLETE));
    REQUIRE(data.can_print_when_observed == true);

    // Verify can_start_new_print is true after the full update
    REQUIRE(state.print_state().can_start_new_print() == true);

    lv_observer_delete(observer);
}

TEST_CASE("Print characterization: parse_print_job_state function",
          "[characterization][print][parse][string]") {
    const std::pair<const char*, PrintJobState> rows[] = {
        {"standby", PrintJobState::STANDBY},     {"printing", PrintJobState::PRINTING},
        {"paused", PrintJobState::PAUSED},       {"complete", PrintJobState::COMPLETE},
        {"cancelled", PrintJobState::CANCELLED}, {"error", PrintJobState::ERROR},
        {"unknown", PrintJobState::STANDBY},
    };
    for (const auto& [wire, expected] : rows) {
        INFO(wire);
        CHECK(parse_print_job_state(wire) == expected);
    }
    CHECK(parse_print_job_state(nullptr) == PrintJobState::STANDBY);
}

TEST_CASE("Print characterization: slicer estimate to time left, before and after a reset",
          "[characterization][print][time][slicer][preprint]") {
    struct Row {
        const char* name;
        int estimate;
        double progress; ///< negative: no progress frame
        double print_duration;
        double total_duration;
        int time_left;
        int reseeded; ///< time left after reset_for_new_print
    };
    const Row rows[] = {
        {"no extrusion yet: slicer scaled by progress", 83, 0.05, 0.0, 30.0, 78, 83},
        {"extrusion: progress estimate wins", 83, 0.25, 20.0, 50.0, 60, 83},
        {"progress 0 keeps the seeded estimate", 83, -1.0, 0.0, 5.0, 83, 83},
        {"below 5%: slicer alone", 2700, 0.03, 90.0, 100.0, 2619, 2700},
        // 2/3 slicer (2565) and 1/3 progress (2850)
        {"5%: blended", 2700, 0.05, 150.0, 160.0, 2660, 2700},
        {"no slicer estimate", 0, 0.50, 700.0, 750.0, 700, 0},
        {"a negative estimate is none", -10, -1.0, 0.0, 0.0, 0, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterState& state = fresh_state();
        auto& print = state.print_state();
        print.set_estimated_print_time(row.estimate);
        helix::ui::UpdateQueue::instance().drain();
        if (row.progress >= 0.0) {
            state.update_from_status(json{{"virtual_sdcard", {{"progress", row.progress}}}});
        }
        state.update_from_status(json{
            {"print_stats",
             {{"print_duration", row.print_duration}, {"total_duration", row.total_duration}}}});
        CHECK(value(print.get_print_time_left_subject()) == row.time_left);

        // A same-file reprint gets no new metadata, so the estimate must survive.
        print.reset_for_new_print();
        CHECK(print.get_estimated_print_time() == row.reseeded);
        CHECK(value(print.get_print_time_left_subject()) == row.reseeded);
        CHECK(value(print.get_print_progress_subject()) == 0);
        CHECK(value(print.get_print_duration_subject()) == 0);
        CHECK(value(print.get_print_elapsed_subject()) == 0);
    }

    // A later estimate replaces the seed at 0% and is ignored once progress has started.
    PrinterState& state = fresh_state();
    auto& print = state.print_state();
    auto estimate = [&print](int seconds) {
        print.set_estimated_print_time(seconds);
        helix::ui::UpdateQueue::instance().drain();
        return value(print.get_print_time_left_subject());
    };
    CHECK(estimate(2000) == 2000);
    CHECK(estimate(1000) == 1000);
    state.update_from_status(json{{"virtual_sdcard", {{"progress", 0.10}}}});
    state.update_from_status(
        json{{"print_stats", {{"print_duration", 100.0}, {"total_duration", 110.0}}}});
    CHECK(value(print.get_print_time_left_subject()) == 900);
    CHECK(estimate(5000) == 900);
}

// Authoritative lifecycle subject

TEST_CASE("print_lifecycle publishes the derived UI state and the previous one",
          "[characterization][print][lifecycle]") {
    PrinterState& state = fresh_state();
    auto check = [&state](PrintState current, PrintState previous) {
        CHECK(state.print_state().get_print_lifecycle() == current);
        CHECK(value(state.print_state().get_print_lifecycle_prev_subject()) ==
              static_cast<int>(previous));
    };

    report(state, "printing");
    check(PrintState::Printing, PrintState::Idle);
    report(state, "paused");
    check(PrintState::Paused, PrintState::Printing);
    report(state, "complete");
    check(PrintState::Complete, PrintState::Paused);
    // An unchanged state must not turn into a self-transition.
    report(state, "complete");
    check(PrintState::Complete, PrintState::Paused);
    // A K2 runs its pre-start block while print_stats still says complete.
    start_phase(state, PrintStartPhase::INITIALIZING);
    check(PrintState::Preparing, PrintState::Complete);
    report(state, "printing");
    check(PrintState::Preparing, PrintState::Complete);
    reset_phase(state);
    check(PrintState::Printing, PrintState::Preparing);
    report(state, "standby");
    check(PrintState::Idle, PrintState::Printing);
}

// Preparing-job ownership

TEST_CASE("A live preparing job keeps phase updates flowing while the printer is inactive",
          "[characterization][print][phase][preparing]") {
    // Preparing used to be a sub-state of Moonraker PRINTING: every phase update
    // after the first was dropped while print_active == 0. That is fine when all
    // pre-print work happens inside PRINT_START, but a host-side pre-start block
    // runs before the printer is handed the job at all, so print_stats still
    // holds the previous job's terminal state for its whole duration. Without
    // this, a commit-armed overlay freezes on the first phase.
    PrinterState& state = fresh_state();

    auto phase = [&state]() {
        return static_cast<PrintStartPhase>(
            lv_subject_get_int(state.print_state().get_print_start_phase_subject()));
    };

    // The previous job finished; the printer is idle and reports COMPLETE.
    state.update_from_status(json{{"print_stats", {{"state", "complete"}}}});
    REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) == 0);

    state.print_state().begin_preparing(helix::PrintJobRef{"next.gcode", "", ""});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(state.print_state().has_preparing_job());
    REQUIRE(phase() == PrintStartPhase::INITIALIZING);

    SECTION("subsequent phases still land while the printer is inactive") {
        state.print_state().set_print_start_state(PrintStartPhase::HOMING, "Homing...", 10);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(phase() == PrintStartPhase::HOMING);

        state.print_state().set_print_start_state(PrintStartPhase::HEATING_BED, "Heating bed...",
                                                  40);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(phase() == PrintStartPhase::HEATING_BED);
    }

    SECTION("retiring the job stops accepting phases again") {
        state.print_state().set_print_start_state(PrintStartPhase::HOMING, "Homing...", 10);
        state.print_state().set_print_start_time_left("~2 min left");
        helix::ui::UpdateQueue::instance().drain();
        state.print_state().clear_print_start_time_left();
        state.print_state().retire_preparing(helix::PreparingExit::Cancelled);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE_FALSE(state.print_state().has_preparing_job());
        REQUIRE(phase() == PrintStartPhase::IDLE);
        auto text = [](lv_subject_t* s) { return std::string(lv_subject_get_string(s)); };
        CHECK(text(state.print_state().get_print_start_message_subject()).empty());
        CHECK(text(state.print_state().get_print_start_time_left_subject()).empty());

        state.print_state().set_print_start_state(PrintStartPhase::HOMING, "Homing...", 10);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(phase() == PrintStartPhase::HOMING); // first phase from IDLE still lands
    }
}

TEST_CASE("begin_preparing clears the previous job's terminal state synchronously",
          "[characterization][print][preparing]") {
    // The reported symptom: the completion badge and the finished job's frozen
    // progress stayed on screen for the whole pre-start block. Commit arming
    // happens on the main thread, so the clear does not wait for a queue drain -
    // the panel must never render a Preparing state alongside the old job's
    // numbers.
    PrinterState& state = fresh_state();

    state.update_from_status(json{{"print_stats", {{"state", "printing"}}}});
    state.update_from_status(json{{"print_stats", {{"state", "complete"}}}});
    REQUIRE(lv_subject_get_int(state.print_state().get_print_outcome_subject()) ==
            static_cast<int>(PrintOutcome::COMPLETE));

    state.print_state().begin_preparing(helix::PrintJobRef{"next.gcode", "", ""});

    // No drain: the clear is synchronous on the commit path.
    REQUIRE(lv_subject_get_int(state.print_state().get_print_outcome_subject()) ==
            static_cast<int>(PrintOutcome::NONE));
    REQUIRE(lv_subject_get_int(state.print_state().get_print_progress_subject()) == 0);
}

// The printer is the authority on what is printing. Klipper reaches `paused` only from a job it
// accepted, and an unsettled claim is cooled by the 30 minute watchdog.
TEST_CASE("A preparing job reconciles against what the printer eventually reports",
          "[characterization][print][preparing][1365]") {
    struct Row {
        const char* job_state;
        const char* filename;
        bool settles;
        helix::PreparingExit exit; ///< only read when settles
    };
    const Row rows[] = {
        {"printing", "mine.gcode", true, helix::PreparingExit::Confirmed},
        {"printing", "subdir/mine.gcode", true, helix::PreparingExit::Confirmed},
        {"printing", "theirs.gcode", true, helix::PreparingExit::Superseded},
        {"paused", "mine.gcode", true, helix::PreparingExit::Confirmed},
        {"paused", "theirs.gcode", true, helix::PreparingExit::Superseded},
        {"standby", "mine.gcode", false, {}},
        {"complete", "previous.gcode", false, {}},
        {"cancelled", "mine.gcode", false, {}},
        {"error", "mine.gcode", false, {}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.job_state, row.filename);
        PrinterState& state = fresh_state();
        auto& print = state.print_state();
        print.begin_preparing(helix::PrintJobRef{"mine.gcode", "", ""});
        state.update_from_status(
            json{{"print_stats", {{"state", row.job_state}, {"filename", row.filename}}}});
        helix::ui::UpdateQueue::instance().drain();

        CHECK(print.has_preparing_job() == !row.settles);
        if (row.settles) {
            CHECK(print.last_preparing_exit() == row.exit);
        } else {
            CHECK(print.get_print_lifecycle() == PrintState::Preparing);
        }
        // Confirmed means the printer took our job, not that PRINT_START is over.
        if (std::string(row.job_state) == "printing" &&
            row.exit == helix::PreparingExit::Confirmed) {
            CHECK(value(print.get_print_start_phase_subject()) !=
                  static_cast<int>(PrintStartPhase::IDLE));
            CHECK(print.get_print_lifecycle() == PrintState::Preparing);
            reset_phase(state);
            CHECK(print.get_print_lifecycle() == PrintState::Printing);
        }
        if (std::string(row.filename) == "theirs.gcode" &&
            std::string(row.job_state) == "printing") {
            CHECK(print.get_print_lifecycle() == PrintState::Printing);
        }
        print.retire_preparing(helix::PreparingExit::Cancelled);
        helix::ui::UpdateQueue::instance().drain();
    }
}

// The preparing window has one owner: print_in_progress is published from the preparing job.

TEST_CASE("a preparing job blocks a second start and every exit reason releases it",
          "[print][preparing]") {
    PrinterState& state = fresh_state();
    auto& print = state.print_state();
    lv_subject_t* in_progress = print.get_print_in_progress_subject();

    for (auto reason : {helix::PreparingExit::Confirmed, helix::PreparingExit::Superseded,
                        helix::PreparingExit::Failed, helix::PreparingExit::Cancelled,
                        helix::PreparingExit::TimedOut}) {
        INFO("exit reason: " << helix::preparing_exit_name(reason));
        REQUIRE(value(in_progress) == 0);
        REQUIRE(print.can_start_new_print());

        print.begin_preparing(helix::PrintJobRef{"job.gcode", "", ""});
        CHECK(value(in_progress) == 1);
        CHECK(print.is_print_in_progress());
        CHECK_FALSE(print.can_start_new_print());

        print.retire_preparing(reason);
        CHECK(value(in_progress) == 0);
        CHECK_FALSE(print.is_print_in_progress());
        CHECK(print.can_start_new_print());
    }
}

TEST_CASE("a preparing job that never confirms times out", "[print][preparing]") {
    // Without this the derived flag would be a one-way latch: a job the printer
    // never acknowledges would leave print_in_progress true forever and the user
    // could not start another print until the app restarted. PreparingExit::
    // TimedOut existed and was handled everywhere, but nothing ever produced it.
    PrinterState& state = fresh_state();
    auto& pps = state.print_state();

    state.print_state().begin_preparing(helix::PrintJobRef{"job.gcode", "", ""});
    REQUIRE(helix::PrinterPrintStateTestAccess::has_preparing_watchdog(pps));

    REQUIRE(helix::PrinterPrintStateTestAccess::fire_preparing_watchdog(pps));

    REQUIRE_FALSE(pps.has_preparing_job());
    REQUIRE(pps.last_preparing_exit() == helix::PreparingExit::TimedOut);
    REQUIRE(lv_subject_get_int(state.print_state().get_print_in_progress_subject()) == 0);
    REQUIRE(pps.can_start_new_print());
}

TEST_CASE("retiring a preparing job disarms its watchdog", "[print][preparing]") {
    // Otherwise a confirmed print would be retired a second time, half an hour
    // in, as a timeout - cooling the heaters mid-print.
    PrinterState& state = fresh_state();
    auto& pps = state.print_state();

    state.print_state().begin_preparing(helix::PrintJobRef{"job.gcode", "", ""});
    state.print_state().retire_preparing(helix::PreparingExit::Confirmed);

    REQUIRE_FALSE(helix::PrinterPrintStateTestAccess::has_preparing_watchdog(pps));
    REQUIRE_FALSE(helix::PrinterPrintStateTestAccess::fire_preparing_watchdog(pps));
    REQUIRE(pps.last_preparing_exit() == helix::PreparingExit::Confirmed);
}
