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

namespace {

PrintEtaInputs excluded(PrintEtaInputs in, double share) {
    in.excluded_share = share;
    return in;
}

} // namespace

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
    helix::ui::UpdateQueue::instance().drain_until_empty();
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
