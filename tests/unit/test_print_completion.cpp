// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_completion.cpp
 * @brief The decisions behind print-ending notifications and their stats
 */

#include "ui_print_completion_modal.h"

#include "display_format.h"
#include "print_completion.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("build_completion_stats omits optional fields when unknown",
          "[print_completion][format]") {
    CHECK(helix::build_completion_stats(60, 0, 10, 500).estimate.empty());
    CHECK(helix::build_completion_stats(60, 120, 10, 0).filament.empty());

    const auto stats = helix::build_completion_stats(60, 120, 10, 500);
    CHECK_FALSE(stats.estimate.empty());
    CHECK_FALSE(stats.filament.empty());
    CHECK_FALSE(stats.duration.empty());
}

TEST_CASE("decide_preparing_exit_action: what each way a start ends reports and cools",
          "[print_completion][preparing][preparing_cancel]") {
    using helix::PreparingExit;
    struct Row {
        const char* name;
        PreparingExit exit;
        bool cancelled;
        bool failed;
        bool cool_down;
    };
    // A pre-start block heats to print temperature, so a start that no print follows
    // drops the heaters. A timeout is a failure: nothing downstream would report it.
    const Row rows[] = {
        {"user cancel", PreparingExit::Cancelled, true, false, true},
        {"failed", PreparingExit::Failed, false, true, true},
        {"timed out", PreparingExit::TimedOut, false, true, true},
        // The printer took the job and ended it: the completion observer reports it,
        // and its end G-code owns the heaters.
        {"ended by the printer", PreparingExit::EndedByPrinter, false, false, false},
        {"confirmed", PreparingExit::Confirmed, false, false, false},
        // Another print is now running and owns the printer.
        {"superseded", PreparingExit::Superseded, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto a = helix::decide_preparing_exit_action(row.exit);
        CHECK(a.notify_cancelled == row.cancelled);
        CHECK(a.notify_failure == row.failed);
        CHECK(a.cool_down == row.cool_down);
    }
}

TEST_CASE("should_notify_print_ended fires only when an active print reaches a terminal state",
          "[print_completion][lifecycle]") {
    using S = PrintState;
    using O = PrintOutcome;
    struct Row {
        S prev;
        S current;
        O outcome;
        bool notify;
    };
    const Row rows[] = {
        {S::Printing, S::Complete, O::COMPLETE, true},
        {S::Printing, S::Cancelled, O::CANCELLED, true},
        {S::Printing, S::Error, O::ERROR, true},
        {S::Paused, S::Cancelled, O::CANCELLED, true},
        // A firmware-side PRINT_START sits at Preparing while print_stats already
        // says printing, so a fault or cancel there goes straight to terminal.
        {S::Preparing, S::Error, O::ERROR, true},
        {S::Preparing, S::Cancelled, O::CANCELLED, true},
        {S::Preparing, S::Complete, O::COMPLETE, true},
        // During a host-side block print_stats still holds the previous job's end;
        // only the outcome, cleared to NONE, tells it from a real ending.
        {S::Preparing, S::Complete, O::NONE, false},
        {S::Preparing, S::Cancelled, O::NONE, false},
        {S::Preparing, S::Error, O::NONE, false},
        // Booting into a terminal state: nothing ended on our watch.
        {S::Idle, S::Complete, O::COMPLETE, false},
        {S::Idle, S::Cancelled, O::CANCELLED, false},
        {S::Printing, S::Paused, O::NONE, false},
        {S::Paused, S::Printing, O::NONE, false},
        {S::Printing, S::Idle, O::NONE, false},
        // Moonraker reports standby after a terminal state.
        {S::Complete, S::Idle, O::COMPLETE, false},
        {S::Cancelled, S::Idle, O::CANCELLED, false},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.prev), static_cast<int>(row.current),
                static_cast<int>(row.outcome));
        CHECK(helix::should_notify_print_ended(row.prev, row.current, row.outcome) == row.notify);
    }
}

TEST_CASE("a new job is the edge from no job into one, and only it takes a result down",
          "[printcompletion][regression][faultmodal][2249]") {
    using S = PrintState;
    // A result dialog describes the job that ended: committing to another one takes
    // it down. Idle must not, since standby follows every terminal state.
    for (S state :
         {S::Idle, S::Preparing, S::Printing, S::Paused, S::Complete, S::Cancelled, S::Error}) {
        CAPTURE(static_cast<int>(state));
        CHECK(started_new_job(state) == (state == S::Preparing || state == S::Printing));
    }
    // A fault dialog the last job left up is swept on this edge, so an edge inside
    // one job would take down a fault that job still owns.
    for (S prev : {S::Idle, S::Complete, S::Cancelled, S::Error}) {
        CAPTURE(static_cast<int>(prev));
        CHECK(began_new_job(prev, S::Preparing));
        CHECK(began_new_job(prev, S::Printing));
    }
    const std::pair<S, S> no_edge[] = {{S::Preparing, S::Printing}, {S::Paused, S::Printing},
                                       {S::Printing, S::Printing},  {S::Printing, S::Paused},
                                       {S::Printing, S::Cancelled}, {S::Cancelled, S::Idle}};
    for (const auto& [prev, current] : no_edge) {
        CAPTURE(static_cast<int>(prev), static_cast<int>(current));
        CHECK_FALSE(began_new_job(prev, current));
    }
}
