// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_print_eta_estimator.cpp
 * @brief The remaining-time ladder, rung by rung.
 *
 * Run with: ./build/bin/helix-tests "[print][eta]"
 *
 * Five rungs decide the number a user watches for hours, and the interesting
 * one blends two disagreeing sources and then smooths the result. Every case
 * here names its own arithmetic rather than restating the implementation's
 * formula, because a test that recomputes the thing under test cannot fail.
 *
 * kNoEstimate is a rung too, and the one most easily broken by accident:
 * returning 0 where there is no answer reads as "finished" on the panel.
 */

#include "ui_update_queue.h"

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "print_eta_estimator.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <cstdlib>

#include "../catch_amalgamated.hpp"

using helix::PrintEtaEstimator;
using helix::PrintEtaInputs;

namespace {

/// A job with a slicer estimate and nothing else established yet.
PrintEtaInputs job(int progress_pct, int print_duration_s, int slicer_estimate_s) {
    PrintEtaInputs in;
    in.progress_pct = progress_pct;
    in.print_duration_s = print_duration_s;
    in.slicer_estimate_s = slicer_estimate_s;
    return in;
}

/// A job whose progress is known as a fraction (virtual_sdcard bytes).
PrintEtaInputs fine_job(double fraction, int print_duration_s, int slicer_estimate_s = 0) {
    PrintEtaInputs in =
        job(static_cast<int>(fraction * 100.0), print_duration_s, slicer_estimate_s);
    in.progress_fraction = fraction;
    return in;
}

} // namespace

TEST_CASE("ETA: while preparing, what is left is the prep plus the whole job", "[print][eta]") {
    PrintEtaEstimator est;
    PrintEtaInputs in;
    in.progress_pct = 0;
    in.preprint_remaining_s = 120;
    in.slicer_estimate_s = 600;

    // 120s of prep still to run, then a 600s job nobody has started.
    CHECK(est.remaining_seconds(in) == 720);

    // The file's header already puts byte progress a sliver above zero.
    in.progress_fraction = 0.003;
    CHECK(est.remaining_seconds(in) == 720);
}

TEST_CASE("ETA: a finished print has nothing left", "[print][eta]") {
    PrintEtaEstimator est;
    CHECK(est.remaining_seconds(job(100, 5000, 6000)) == 0);
}

TEST_CASE("ETA: under 5 percent the slicer estimate stands alone", "[print][eta]") {
    PrintEtaEstimator est;

    // 4% done of a 1000s job leaves 96% of it, and the four seconds of evidence
    // the printer has produced so far are not worth extrapolating from - note
    // the wildly wrong print_duration is ignored entirely.
    CHECK(est.remaining_seconds(job(4, 1, 1000)) == 960);
}

TEST_CASE("ETA: past the blend window it extrapolates the observed rate", "[print][eta]") {
    PrintEtaEstimator est;

    // Half done in 600s, so the other half should also take about 600s. Above
    // the blend window, so the slicer's opinion does not enter.
    CHECK(est.remaining_seconds(job(50, 600, 99999)) == 600);
}

TEST_CASE("ETA: with no elapsed print time there is no rate, so the slicer answers",
          "[print][eta]") {
    PrintEtaEstimator est;

    // Progress without a clock: half of a 1000s job remains.
    CHECK(est.remaining_seconds(job(50, 0, 1000)) == 500);
}

TEST_CASE("ETA: inside the blend window the answer sits between the two sources", "[print][eta]") {
    // 5% done after 100s extrapolates to 1900s remaining, which is what a tiny
    // sample does to you. The slicer says 950s. The blend has to land strictly
    // between them, or it is not blending.
    PrintEtaEstimator blended;
    const int with_slicer = blended.remaining_seconds(job(5, 100, 1000));

    PrintEtaEstimator bare;
    const int without_slicer = bare.remaining_seconds(job(5, 100, 0));

    CHECK(without_slicer == 1900);
    CHECK(with_slicer > 950);
    CHECK(with_slicer < 1900);
}

TEST_CASE("ETA: the blend hands over cleanly at the top of the window", "[print][eta]") {
    // At 15% the slicer's weight has fallen to zero, so blended and bare must
    // agree. A weight that does not reach zero makes the number jump the moment
    // the blend switches off.
    PrintEtaEstimator blended;
    PrintEtaEstimator bare;
    CHECK(blended.remaining_seconds(job(15, 600, 9000)) == bare.remaining_seconds(job(15, 600, 0)));
}

TEST_CASE("ETA: the estimate is smoothed, not snapped, toward a new rate", "[print][eta]") {
    PrintEtaEstimator est;

    // First sample seeds: 600s elapsed at 50% extrapolates to 600s left.
    REQUIRE(est.remaining_seconds(fine_job(0.5, 600)) == 600);

    // The next ten seconds ran slower than that pace: 0.505 at 610s
    // extrapolates to about 598s left, while counting down from 600 says 590.
    // Ten seconds of evidence
    // against a minute-long smoothing window moves the answer only part of the
    // way from the countdown toward the fresh extrapolation.
    const int next = est.remaining_seconds(fine_job(0.505, 610));
    CHECK(next > 590);
    CHECK(next < 597);
}

TEST_CASE("ETA: whole-percent progress never makes the estimate jump", "[print][eta]") {
    // A 3600s job reporting progress only in whole percents (M73), sampled four
    // times a second the way Moonraker delivers print_stats. Between percent
    // ticks nothing new is known, so the published number must fall by the
    // time that passed and nothing more; a tick must not throw it around.
    // Extrapolating from the whole percent alone swings it by T/p every tick:
    // 360s at 10%.
    PrintEtaEstimator est;
    int previous = est.remaining_seconds(job(1, 36, 3600));
    REQUIRE(previous != PrintEtaEstimator::kNoEstimate);
    int worst_jump = 0;
    for (int quarter = 37 * 4; quarter <= 3564 * 4; ++quarter) {
        const int elapsed = quarter / 4;
        const int now = est.remaining_seconds(job(elapsed / 36, elapsed, 3600));
        worst_jump = std::max(worst_jump, std::abs(previous - now));
        previous = now;
    }
    // A frame advances at most one second of print time.
    CHECK(worst_jump <= 2);
    // And the countdown still lands on the truth: 36s of a 3600s job remain.
    CHECK(std::abs(previous - 36) <= 5);
}

TEST_CASE("ETA: fine-grained progress tracks the real remaining time", "[print][eta]") {
    // Byte progress arrives as a fraction. On a print running exactly at its
    // pace, the estimate should sit on the true remaining time from the moment
    // the blend with the slicer stops, and never step by more than a frame.
    PrintEtaEstimator est;
    int previous = est.remaining_seconds(fine_job(0.01, 36, 3600));
    int worst_jump = 0;
    int worst_error = 0;
    for (int elapsed = 37; elapsed <= 3564; ++elapsed) {
        const int now = est.remaining_seconds(fine_job(elapsed / 3600.0, elapsed, 3600));
        worst_jump = std::max(worst_jump, std::abs(previous - now));
        if (elapsed >= 540) { // past the 15% blend window
            worst_error = std::max(worst_error, std::abs(now - (3600 - elapsed)));
        }
        previous = now;
    }
    CHECK(worst_jump <= 2);
    CHECK(worst_error <= 5);
}

TEST_CASE("ETA: a pause holds the estimate where it stood", "[print][eta]") {
    // print_duration stops while paused, and frames keep arriving.
    PrintEtaEstimator est;
    REQUIRE(est.remaining_seconds(fine_job(0.5, 1800)) == 1800);
    for (int frame = 0; frame < 100; ++frame) {
        CHECK(est.remaining_seconds(fine_job(0.5, 1800)) == 1800);
    }
}

TEST_CASE("ETA: a print that slows down is followed within a few minutes", "[print][eta]") {
    // Half of a 3600s job in 1800s, then the rest at three quarters speed: the
    // second half takes 2400s. Smoothing must not hold on to the old pace.
    PrintEtaEstimator est;
    for (int elapsed = 1700; elapsed <= 1800; ++elapsed) {
        (void)est.remaining_seconds(fine_job(elapsed / 3600.0, elapsed));
    }
    int now = 0;
    const int slow_for = 300;
    for (int t = 1; t <= slow_for; ++t) {
        const double fraction = 0.5 + 0.5 * t / 2400.0;
        now = est.remaining_seconds(fine_job(fraction, 1800 + t));
    }
    // The extrapolation itself has only partly caught up after 300s (it divides
    // all 2100s by all progress so far), so compare against it, not the truth.
    const double fraction = 0.5 + 0.5 * slow_for / 2400.0;
    const double extrapolated = (1800.0 + slow_for) * (1.0 - fraction) / fraction;
    CHECK(std::abs(now - extrapolated) <= 0.03 * extrapolated);
    // And it has moved well off the old pace, which would say 1500s.
    CHECK(now > 1560);
}

TEST_CASE("ETA: a stall near the end never reads as finished", "[print][eta]") {
    // 95% of a 3600s job, 180s left. A 300s tool change follows: print time
    // runs, progress does not. Counting down alone would reach 0:00 two
    // minutes into it with the job still unfinished.
    PrintEtaEstimator est;
    REQUIRE(est.remaining_seconds(fine_job(0.95, 3420)) == 180);
    int lowest = 180;
    for (int t = 1; t <= 300; ++t) {
        lowest = std::min(lowest, est.remaining_seconds(fine_job(0.95, 3420 + t)));
    }
    CHECK(lowest > 0);
}

TEST_CASE("ETA: a print clock that runs backwards starts the estimate over", "[print][eta]") {
    // A new print the reset never reached: its clock restarts below the last
    // sample. Counting down by a negative interval would add the old print's
    // time to the new one's estimate.
    PrintEtaEstimator est;
    REQUIRE(est.remaining_seconds(fine_job(0.5, 3000)) == 3000);
    CHECK(est.remaining_seconds(fine_job(0.25, 100)) == 300);
}

TEST_CASE("ETA: reset forgets the previous print", "[print][eta]") {
    PrintEtaEstimator est;
    REQUIRE(est.remaining_seconds(job(50, 600, 0)) == 600);

    // Without the reset the next print's first sample would be averaged against
    // the last print's final answer, which is how a short job inherits a long
    // job's ETA.
    est.reset();
    CHECK(est.remaining_seconds(job(50, 800, 0)) == 800);
}

TEST_CASE("ETA: inputs that support no answer say so rather than saying zero", "[print][eta]") {
    PrintEtaEstimator est;

    // Nothing started and no slicer estimate: zero here would render as a
    // finished print.
    CHECK(est.remaining_seconds(job(0, 0, 0)) == PrintEtaEstimator::kNoEstimate);

    // Preparing, but the file carried no estimate to add the prep to.
    PrintEtaInputs prep_only;
    prep_only.progress_pct = 0;
    prep_only.preprint_remaining_s = 120;
    CHECK(est.remaining_seconds(prep_only) == PrintEtaEstimator::kNoEstimate);

    // Underway, but with neither a clock nor an estimate to go on.
    CHECK(est.remaining_seconds(job(40, 0, 0)) == PrintEtaEstimator::kNoEstimate);
}

namespace {

/// A sample from a job whose preparation ended at prep_clock_s of print_duration
/// with the job prep_fraction of the way through.
PrintEtaInputs after_prep(PrintEtaInputs in, int prep_clock_s, double prep_fraction = 0.0) {
    in.prep_clock_s = prep_clock_s;
    in.prep_fraction = prep_fraction;
    return in;
}

} // namespace

TEST_CASE("ETA: preparation on the print clock is not extrapolated as printing",
          "[print][eta][prep_clock]") {
    PrintEtaEstimator est;
    // Ten minutes of preparation, then 500 seconds printing half the job.
    CHECK(est.remaining_seconds(after_prep(job(50, 1100, 1000), 600)) == 500);
}

TEST_CASE("ETA: progress already made when preparation ended is not credited to printing",
          "[print][eta][prep_clock]") {
    PrintEtaEstimator est;
    // Thumbnails put the file 10% in before the first printed move: 400s
    // printed the 40 points from 10% to 50%, 10s per point, 50 points left.
    CHECK(est.remaining_seconds(after_prep(fine_job(0.5, 1000), 600, 0.10)) == 500);
}

TEST_CASE("ETA: a clock below the end of preparation is another job's sample",
          "[print][eta][prep_clock]") {
    PrintEtaEstimator est;
    // 500s at 50% with no offset taken: 500s left, not a negative rate.
    CHECK(est.remaining_seconds(after_prep(job(50, 500, 1000), 600)) == 500);
}

TEST_CASE("ETA: a sliver of progress past preparation leaves the rate uncorrected",
          "[print][eta][prep_clock]") {
    PrintEtaEstimator est;
    // 0.0001 points of the file past the end of preparation. Divided by that, 3000s of
    // printing reads as billions of seconds; the whole clock over 1% stands
    // instead: 3600s per point, 99 points left.
    CHECK(est.remaining_seconds(after_prep(fine_job(0.01, 3600), 600, 0.009999)) == 356400);
}

namespace {

nlohmann::json clock_frame(double print_duration_s) {
    return {{"print_stats",
             {{"print_duration", print_duration_s}, {"total_duration", print_duration_s + 100}}}};
}

nlohmann::json bytes_frame(double progress) {
    return {{"virtual_sdcard", {{"progress", progress}}}};
}

nlohmann::json progress_frame(double print_duration_s, double progress) {
    nlohmann::json frame = clock_frame(print_duration_s);
    frame["virtual_sdcard"] = {{"progress", progress}};
    return frame;
}

nlohmann::json m73_frame(double percent, double file_percent) {
    nlohmann::json frame = bytes_frame(file_percent / 100.0);
    frame["display_status"] = {{"progress", percent / 100.0}};
    return frame;
}

void set_phase(helix::PrinterState& state, helix::PrintStartPhase phase) {
    state.print_state().set_print_start_state(phase, "", 0);
    helix::ui::UpdateQueue::instance().drain();
}

/// A job whose PRINT_START extrudes a prime blob and then spends ten minutes
/// loading lanes on print_duration's clock.
/// A macro sends its own M73, which reads held_m73 when printing starts: 0 has
/// lapsed to the byte position.
void run_prep(helix::PrinterState& state, double held_m73 = 0.0) {
    state.update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    nlohmann::json start = progress_frame(0, 0.0);
    start["print_stats"]["state"] = "printing";
    state.update_from_status(start);
    set_phase(state, helix::PrintStartPhase::HOMING);
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Preparing);
    for (const double percent : {0.1, held_m73 / 100.0}) {
        state.update_from_status(nlohmann::json{{"display_status", {{"progress", percent}}}});
    }
    state.update_from_status(clock_frame(600));
    set_phase(state, helix::PrintStartPhase::IDLE);
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Printing);
}

/// The same, then byte 3% to 53% in 500s: 10s per point, 470s for the 47 points left.
void run_prep_then_print(helix::PrinterState& state) {
    run_prep(state);
    // The byte position stood still through PRINT_START, so its first move
    // after the reset arrives once printing starts.
    state.update_from_status(bytes_frame(0.03));
    state.update_from_status(bytes_frame(0.53));
    state.update_from_status(clock_frame(1100));
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "ETA: a PRINT_START that extrudes and keeps preparing does not inflate the time "
                 "left, this print or the next",
                 "[print][eta][prep_clock][printer_state]") {
    lv_init_safe();
    helix::PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto* time_left = state.print_state().get_print_time_left_subject();
    run_prep_then_print(state);
    CHECK(lv_subject_get_int(time_left) == 470);

    // The next job, with no preparation this app saw, is 800s in at 40%:
    // 20s per point over 60 points. The first job's mark (600s at byte 3%) would
    // say 324s.
    state.update_from_status(nlohmann::json{{"print_stats", {{"state", "complete"}}}});
    state.update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    nlohmann::json next = progress_frame(0, 0.0);
    next["print_stats"]["state"] = "printing";
    state.update_from_status(next);
    state.update_from_status(bytes_frame(0.4));
    state.update_from_status(clock_frame(800));
    CHECK(lv_subject_get_int(time_left) == 1200);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "ETA: a new print's reset forgets where the last preparation ended",
                 "[print][eta][prep_clock][printer_state]") {
    lv_init_safe();
    helix::PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto* time_left = state.print_state().get_print_time_left_subject();
    run_prep_then_print(state);
    REQUIRE(lv_subject_get_int(time_left) == 470);

    // The reset every new print runs, with no job-state edge after it: 800s at
    // 40% is 1200s left. The last preparation's mark (600s at byte 3%) would
    // say 324s.
    state.print_state().reset_for_new_print();
    state.update_from_status(bytes_frame(0.4));
    state.update_from_status(clock_frame(800));
    CHECK(lv_subject_get_int(time_left) == 1200);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "ETA: with M73 the rate after preparation follows the slicer's percent, not bytes",
                 "[print][eta][prep_clock][printer_state]") {
    // A slow first layer with few bytes, then dense layers. Printing reaches M73
    // 1% at 643s, and the time left is the rate since then over the points left.
    struct Row {
        double held_m73, first_m73, m73, file_percent;
        int clock_s, slicer_s, time_left;
    };
    const Row rows[] = {
        {0, 1, 15, 1.9, 1239, 0, 3618},  // 596s for 14 points, 85 left; bytes say 10.9 hours
        {0, 1, 54, 64.7, 2852, 0, 1917}, // 2209s for 53 points, 46 left; bytes say 20 min
        // Only a macro's M73: 3000s for bytes 0.3% to 50%, 50 points left.
        {10, 10, 10, 50, 3600, 0, 3018},
        // The first M73 is 8% of 720s, with the preparation still on the clock.
        {0, 8, 8, 8.1, 658, 720, 662},
    };
    lv_init_safe();
    for (const Row& r : rows) {
        CAPTURE(r.m73);
        helix::PrinterState& state = get_printer_state();
        PrinterStateTestAccess::reset(state);
        state.init_subjects(false);
        state.print_state().set_estimated_print_time(r.slicer_s);
        run_prep(state, r.held_m73);
        state.update_from_status(m73_frame(std::max(r.held_m73, 0.3), 0.3));
        state.update_from_status(clock_frame(643));
        state.update_from_status(m73_frame(r.first_m73, 0.4));
        state.update_from_status(m73_frame(r.m73, r.file_percent));
        state.update_from_status(clock_frame(r.clock_s));
        CHECK(lv_subject_get_int(state.print_state().get_print_time_left_subject()) == r.time_left);
        CHECK(lv_subject_get_int(state.print_state().get_print_progress_subject()) ==
              (r.held_m73 > 0 ? r.file_percent : r.m73));
        state.update_from_status(nlohmann::json{{"print_stats", {{"state", "complete"}}}});
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "ETA: an app started in the middle of a print leaves the preparation out",
                 "[print][eta][prep_clock][printer_state]") {
    lv_init_safe();
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    state.print_state().set_estimated_print_time(6000);
    auto* time_left = state.print_state().get_print_time_left_subject();
    // 600s of preparation, then 60s per M73 percent. The app joins late in percent 30.
    nlohmann::json joined = clock_frame(2455);
    joined["print_stats"]["state"] = "printing";
    joined.update(m73_frame(30, 20));
    state.update_from_status(joined);
    state.update_from_status(clock_frame(2455));
    CHECK(lv_subject_get_int(time_left) == 4200);
    for (const int percent : {31, 32, 41}) {
        state.update_from_status(clock_frame(600 + 60 * percent));
        state.update_from_status(m73_frame(percent, percent - 10));
        state.update_from_status(clock_frame(600 + 60 * percent));
        CHECK(std::abs(lv_subject_get_int(time_left) - 60 * (100 - percent)) <= 60);
    }
}
