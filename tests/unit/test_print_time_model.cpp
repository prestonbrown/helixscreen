// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "preprint_predictor.h"
#include "print_start_phase.h"
#include "print_time_model.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using helix::PrintTimeModel;

namespace {
/// A printer whose starts take 300s plus 4s per degree of bed climb, purge 40s
/// on the print clock, and print 10% slower than sliced. One job a day, so
/// every bed starts cold.
std::vector<PrintTimeModel::Job> cold_jobs(int count) {
    std::vector<PrintTimeModel::Job> jobs;
    for (int i = 0; i < count; ++i) {
        const double sliced = 600.0 + 900.0 * (i % 10);
        const double bed = i % 2 ? 100.0 : 60.0;
        const double start = 300.0 + 4.0 * (bed - 25.0);
        const double print = 40.0 + 1.1 * sliced;
        const double at = 1.7e9 + 86400.0 * i;
        jobs.push_back({"job" + std::to_string(i), at, at + start + print, print, start + print,
                        sliced, bed, true});
    }
    return jobs;
}
} // namespace

TEST_CASE("PrintTimeModel: one job teaches the start and leaves the slicer's number alone",
          "[print][time_model]") {
    const auto model = PrintTimeModel::fit(cold_jobs(1));
    CHECK(model.print_seconds(3600) == 3600);
    CHECK(model.start_seconds(50.0f).value_or(0) == Catch::Approx(440));
    CHECK(PrintTimeModel::fit(cold_jobs(20)).print_seconds(0) == 0);
}

TEST_CASE("PrintTimeModel: printing and start are learned apart, outliers and all",
          "[print][time_model]") {
    auto jobs = cold_jobs(30);
    jobs[24].slicer_estimate = 72000.0; // most objects excluded from a 20 h plate
    for (size_t i : {25, 27, 29}) {
        jobs[i].total_duration += 2400.0; // paused for filament swaps
    }
    const auto model = PrintTimeModel::fit(jobs);
    CHECK(model.print_seconds(3600) == Catch::Approx(4000).margin(80));
    CHECK(*model.start_seconds(75.0f) == Catch::Approx(600).margin(5));
    CHECK(*model.start_seconds(35.0f) == Catch::Approx(440).margin(5));
}

TEST_CASE("PrintTimeModel: preparation on the print clock is counted once", "[print][time_model]") {
    const int purge = GENERATE(40, 600);
    const int host_block = GENERATE(0, 200);
    auto jobs = cold_jobs(20);
    std::vector<PrintTimeModel::TimedStart> starts;
    for (size_t i = 0; i < jobs.size(); ++i) {
        jobs[i].print_duration += purge - 40;
        jobs[i].total_duration += purge - 40;
        if (i >= 15) { // this app's own clock stops after the purge
            const int prep =
                static_cast<int>(jobs[i].total_duration - jobs[i].print_duration) + purge;
            starts.push_back({static_cast<int64_t>(jobs[i].start_time) + prep, prep + host_block});
        }
    }
    const auto before = PrintTimeModel::fit(jobs);
    const auto after = PrintTimeModel::fit(jobs, starts);
    CHECK(after.print_seconds(3600) == Catch::Approx(before.print_seconds(3600) - purge).margin(1));
    CHECK(*after.start_seconds(75.0f) == Catch::Approx(*before.start_seconds(75.0f) + purge));
}

TEST_CASE("PrintTimeModel: long prints do not put their minutes on a short file",
          "[print][time_model]") {
    auto jobs = cold_jobs(3); // three runs of one length, 10% slow: no slope to see
    for (auto& j : jobs) {
        j.slicer_estimate = 18000.0;
        j.print_duration = 19800.0;
        j.total_duration = 20100.0;
    }
    const auto model = PrintTimeModel::fit(jobs);
    CHECK(model.print_seconds(18000) == Catch::Approx(19800).margin(5));
    CHECK(model.print_seconds(600) == Catch::Approx(660).margin(5));
}

TEST_CASE("PreprintPredictor: history sets the total until the app has timed a start",
          "[print][time_model]") {
    helix::PreprintPredictor predictor;
    const helix::PreprintHeating heating{60.0f, 120.0f, true};
    const auto shape = predictor.estimate(heating).durations;
    predictor.set_history_total(500.0f);
    CHECK(predictor.estimate(heating).total_seconds == Catch::Approx(500));
    CHECK(predictor.estimate(heating).durations == shape);

    // Never less than the heating this start owes
    CHECK(predictor.estimate({300.0f, 400.0f, true}).total_seconds == Catch::Approx(700));

    predictor.add_entry(
        {200, 1700000000, {{static_cast<int>(helix::PrintStartPhase::HOMING), 25}}});
    CHECK(predictor.estimate(heating).total_seconds == Catch::Approx(200));
}
