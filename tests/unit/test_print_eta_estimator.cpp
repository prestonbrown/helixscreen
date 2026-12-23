// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// Rows name their own numbers: an expected value computed with the code's formula cannot fail.
// kNoEstimate is not zero, which the panel would show as "finished".

#include "../helix_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "print_eta_estimator.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_cache_registry.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <cstdlib>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

TEST_CASE("ETA: the rungs that need no observed rate", "[print][eta]") {
    constexpr int kNone = PrintEtaEstimator::kNoEstimate;
    struct Row {
        const char* name;
        int progress_pct, print_duration_s, slicer_s, preprint_s;
        double fraction;
        int expected;
    };
    const Row rows[] = {
        {"preparing: the prep plus the whole job", 0, 0, 600, 120, -1.0, 720},
        {"preparing, the file header already a sliver in", 0, 0, 600, 120, 0.003, 720},
        {"finished", 100, 5000, 6000, 0, -1.0, 0},
        {"under 5 percent the slicer stands alone", 4, 1, 1000, 0, -1.0, 960},
        {"no print clock: the slicer answers", 50, 0, 1000, 0, -1.0, 500},
        {"nothing to go on is not zero", 0, 0, 0, 0, -1.0, kNone},
        {"preparing with no slicer estimate", 0, 0, 0, 120, -1.0, kNone},
        {"underway with no clock or estimate", 40, 0, 0, 0, -1.0, kNone},
        // The slicer's weight is zero from 15%, so this is the bare extrapolation.
        {"top of the blend window", 15, 600, 9000, 0, -1.0, 3400},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrintEtaEstimator est;
        PrintEtaInputs in = job(row.progress_pct, row.print_duration_s, row.slicer_s);
        in.preprint_remaining_s = row.preprint_s;
        if (row.fraction >= 0.0) {
            in.progress_fraction = row.fraction;
        }
        CHECK(est.remaining_seconds(in) == row.expected);
    }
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

TEST_CASE("ETA: a steady print counts down without jumping", "[print][eta]") {
    // A 3600s job at its slicer's pace, sampled four times a second as
    // Moonraker delivers print_stats. Between progress ticks the number falls
    // by the time that passed and nothing more; extrapolating from a whole
    // percent (M73) alone swings it by elapsed/percent every tick, 360s at 10%.
    // Byte progress keeps it on the truth once the slicer blend ends at 15%.
    for (const bool whole_percent : {true, false}) {
        CAPTURE(whole_percent);
        const auto frame = [whole_percent](int elapsed) {
            return whole_percent ? job(elapsed / 36, elapsed, 3600)
                                 : fine_job(elapsed / 3600.0, elapsed, 3600);
        };
        PrintEtaEstimator est;
        int previous = est.remaining_seconds(frame(36));
        REQUIRE(previous != PrintEtaEstimator::kNoEstimate);
        int worst_jump = 0;
        int worst_error = 0;
        for (int quarter = 37 * 4; quarter <= 3564 * 4; ++quarter) {
            const int elapsed = quarter / 4;
            const int now = est.remaining_seconds(frame(elapsed));
            worst_jump = std::max(worst_jump, std::abs(previous - now));
            if (!whole_percent && elapsed >= 540) {
                worst_error = std::max(worst_error, std::abs(now - (3600 - elapsed)));
            }
            previous = now;
        }
        CHECK(worst_jump <= 2);
        CHECK(worst_error <= 5);
        // 36s of the job remain.
        CHECK(std::abs(previous - 36) <= 5);
    }
}

TEST_CASE("ETA: the countdown follows the print clock", "[print][eta]") {
    PrintEtaEstimator est;
    SECTION("a pause holds the estimate, and a clock that runs backwards starts over") {
        // Half done in 3000s leaves 3000s; past the blend window the slicer's
        // opinion does not enter. print_duration stops while paused, and
        // frames keep arriving.
        REQUIRE(est.remaining_seconds(fine_job(0.5, 3000, 99999)) == 3000);
        for (int frame = 0; frame < 100; ++frame) {
            CHECK(est.remaining_seconds(fine_job(0.5, 3000, 99999)) == 3000);
        }
        // A new print the reset never reached restarts its clock below the last
        // sample. Counting down by a negative interval would add the old
        // print's time to the new one's estimate.
        CHECK(est.remaining_seconds(fine_job(0.25, 100)) == 300);
    }
    SECTION("a change of pace is smoothed, not snapped") {
        REQUIRE(est.remaining_seconds(fine_job(0.5, 600)) == 600);
        // 0.505 at 610s extrapolates to about 598s left; counting down says
        // 590. Ten seconds of evidence against a minute-long smoothing window
        // moves the answer only part of the way.
        const int next = est.remaining_seconds(fine_job(0.505, 610));
        CHECK(next > 590);
        CHECK(next < 597);
    }
    SECTION("a print that slows down is followed within a few minutes") {
        // Half of a 3600s job in 1800s, then the rest at three quarters speed.
        for (int elapsed = 1700; elapsed <= 1800; ++elapsed) {
            (void)est.remaining_seconds(fine_job(elapsed / 3600.0, elapsed));
        }
        int now = 0;
        for (int t = 1; t <= 300; ++t) {
            now = est.remaining_seconds(fine_job(0.5 + 0.5 * t / 2400.0, 1800 + t));
        }
        // The extrapolation itself has only partly caught up after 300s (it
        // divides all 2100s by all progress so far), so compare against it,
        // and against the old pace, which would say 1500s.
        const double fraction = 0.5 + 0.5 * 300 / 2400.0;
        const double extrapolated = 2100.0 * (1.0 - fraction) / fraction;
        CHECK(std::abs(now - extrapolated) <= 0.03 * extrapolated);
        CHECK(now > 1560);
    }
    SECTION("a stall near the end never reads as finished") {
        // 95% of a 3600s job, 180s left, then a 300s tool change: print time
        // runs, progress does not. Counting down alone reaches 0:00 two minutes
        // into it with the job unfinished.
        REQUIRE(est.remaining_seconds(fine_job(0.95, 3420)) == 180);
        int lowest = 180;
        for (int t = 1; t <= 300; ++t) {
            lowest = std::min(lowest, est.remaining_seconds(fine_job(0.95, 3420 + t)));
        }
        CHECK(lowest > 0);
    }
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

namespace {

PrintEtaInputs excluded(PrintEtaInputs in, double share) {
    in.excluded_share = share;
    return in;
}

} // namespace

TEST_CASE("ETA: excluded work comes out of what is left", "[print][eta][exclude_object]") {
    struct Row {
        const char* name;
        int progress_pct, print_duration_s, slicer_s, preprint_s;
        double share;
        int low, high;
    };
    const Row rows[] = {
        {"under 5 percent", 4, 1, 1000, 0, 0.5, 480, 480},
        {"before the print clock starts", 40, 0, 1000, 0, 0.5, 300, 300},
        {"while preparing: the job shrinks, not the prep", 0, 0, 600, 120, 0.5, 420, 420},
        {"half done with no clock", 50, 0, 1000, 0, 0.5, 250, 250},
        // 900s extrapolated and 450s from the slicer's half job, weighted 2:1.
        {"inside the blend window", 10, 100, 1000, 0, 0.5, 749, 750},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrintEtaEstimator est;
        PrintEtaInputs in = job(row.progress_pct, row.print_duration_s, row.slicer_s);
        in.preprint_remaining_s = row.preprint_s;
        in.excluded_share = row.share;
        const int left = est.remaining_seconds(in);
        CHECK(left >= row.low);
        CHECK(left <= row.high);
    }
    // Mid-print, the rate seen so far is scaled at once, with no smoothing toward the old answer.
    for (const auto& [share, expected] : {std::pair{0.5, 300}, std::pair{0.75, 150}}) {
        CAPTURE(share);
        PrintEtaEstimator est;
        REQUIRE(est.remaining_seconds(job(50, 600, 0)) == 600);
        PrintEtaInputs in = job(50, 600, 0);
        in.excluded_share = share;
        CHECK(est.remaining_seconds(in) == expected);
    }
}

TEST_CASE("ETA: after an exclusion the rate observed since then takes over",
          "[print][eta][exclude_object]") {
    PrintEtaEstimator est;
    REQUIRE(est.remaining_seconds(job(50, 600, 0)) == 600);
    REQUIRE(est.remaining_seconds(excluded(job(50, 600, 0), 0.5)) == 300);

    // The ten points since the exclusion took 90s, 9s per percent rather than
    // the 6s the share predicted, so 40% left is 360s. The countdown from the
    // exclusion says 300 - 90 = 210s, and 90s of evidence pulls it
    // 1 - exp(-90/60) of the way toward 360: 210 + 0.777 * 150 = 326.
    CHECK(est.remaining_seconds(excluded(job(60, 690, 0), 0.5)) == 326);
}

TEST_CASE("ETA: parts excluded before printing leave the observed rate alone",
          "[print][eta][exclude_object]") {
    PrintEtaEstimator est;
    // Excluded at 0%: no second of the print was spent on the excluded parts.
    REQUIRE(est.remaining_seconds(excluded(job(0, 0, 1000), 0.5)) ==
            PrintEtaEstimator::kNoEstimate);
    CHECK(est.remaining_seconds(excluded(job(50, 600, 1000), 0.5)) == 600);
}

TEST_CASE(
    "ETA: parts already excluded when the estimator first sees the print leave the rate alone",
    "[print][eta][exclude_object]") {
    // Started or reconnected mid-print: when the parts were excluded is
    // unknown, so the rate observed so far stands for the work still left.
    PrintEtaEstimator est;
    CHECK(est.remaining_seconds(excluded(job(50, 600, 0), 0.5)) == 600);
    // Still 12s per percent ten points on, so 40% left is 480s, which is also
    // where counting 120s down from 600s lands. Halving the earlier rate for
    // the exclusion would have said 240s.
    CHECK(est.remaining_seconds(excluded(job(60, 720, 0), 0.5)) == 480);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "ETA: an exclusion in a status frame shrinks the time left until the printer "
                 "changes",
                 "[print][eta][exclude_object][printer_state]") {
    lv_init_safe();
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    state.update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    state.update_from_status(nlohmann::json{
        {"print_stats",
         {{"state", "printing"}, {"print_duration", 600.0}, {"total_duration", 620.0}}},
        {"virtual_sdcard", {{"progress", 0.5}}},
        {"exclude_object",
         {{"objects", {{{"name", "a"}}, {{"name", "b"}}}},
          {"excluded_objects", nlohmann::json::array()},
          {"current_object", "b"}}}});
    auto* time_left = state.print_state().get_print_time_left_subject();
    const nlohmann::json tick = {
        {"print_stats", {{"print_duration", 600.0}, {"total_duration", 620.0}}}};

    state.update_from_status(tick);
    REQUIRE(lv_subject_get_int(time_left) == 600);

    // One of the two parts excluded halves the work per percent: 300s left.
    state.update_from_status(nlohmann::json{{"exclude_object", {{"excluded_objects", {"a"}}}}});
    state.update_from_status(tick);
    CHECK(lv_subject_get_int(time_left) == 300);

    // The next printer's first frame owes nothing to the last one's exclusions.
    helix::PrinterCacheRegistry::instance().invalidate_all();
    state.update_from_status(tick);
    CHECK(lv_subject_get_int(time_left) == 600);
}

namespace {

/// A sample from a job whose preparation ended at prep_clock_s of print_duration
/// with the file prep_file_fraction of the way through. Unless the sample says
/// otherwise, its progress is the file's byte position.
PrintEtaInputs after_prep(PrintEtaInputs in, int prep_clock_s, double prep_file_fraction = 0.0) {
    in.prep_clock_s = prep_clock_s;
    in.prep_file_fraction = prep_file_fraction;
    if (in.file_fraction < 0.0) {
        in.file_fraction =
            in.progress_fraction >= 0.0 ? in.progress_fraction : in.progress_pct / 100.0;
    }
    return in;
}

} // namespace

TEST_CASE("ETA: the preparation share of the print clock is not extrapolated as printing",
          "[print][eta][prep_clock]") {
    struct Row {
        const char* name;
        double fraction, file_fraction;
        int print_duration_s, slicer_s;
        double prep_file_fraction;
        int expected;
    };
    const Row rows[] = {
        {"10 min preparing, then half the job in 500s", 0.5, -1.0, 1100, 1000, 0.0, 500},
        {"file already 10% in when preparation ended", 0.5, -1.0, 1000, 0, 0.10, 500},
        // M73 reads 12% while the file is at byte 22%: the printed span is measured in bytes.
        {"M73 taking over from file bytes", 0.12, 0.22, 1100, 0, 0.10, 3250},
        {"a clock below the mark is another job's sample", 0.5, -1.0, 500, 1000, 0.0, 500},
        // The whole clock over 1% stands: 3600s per point, 99 points left.
        {"a sliver past preparation", 0.01, -1.0, 3600, 0, 0.009999, 356400},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrintEtaEstimator est;
        PrintEtaInputs in = fine_job(row.fraction, row.print_duration_s, row.slicer_s);
        in.file_fraction = row.file_fraction;
        CHECK(est.remaining_seconds(after_prep(in, 600, row.prep_file_fraction)) == row.expected);
    }
}

TEST_CASE("ETA: object exclusion scales observed printing rather than preparation",
          "[print][eta][prep_clock][exclude_object]") {
    PrintEtaEstimator est;
    REQUIRE(est.remaining_seconds(after_prep(job(50, 1100, 1000), 600)) == 500);
    CHECK(est.remaining_seconds(excluded(after_prep(job(50, 1100, 1000), 600), 0.5)) == 250);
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

void set_phase(helix::PrinterState& state, helix::PrintStartPhase phase) {
    state.print_state().set_print_start_state(phase, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

/// A job whose PRINT_START extrudes a prime blob and then spends ten minutes
/// loading lanes on print_duration's clock, then prints from byte 3% to 53% in
/// 500s: 10s per point, 470s for the 47 points left.
void run_prep_then_print(helix::PrinterState& state) {
    state.update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    nlohmann::json start = progress_frame(0, 0.0);
    start["print_stats"]["state"] = "printing";
    state.update_from_status(start);
    set_phase(state, helix::PrintStartPhase::HOMING);
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Preparing);
    state.update_from_status(clock_frame(600));
    set_phase(state, helix::PrintStartPhase::IDLE);
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Printing);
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
