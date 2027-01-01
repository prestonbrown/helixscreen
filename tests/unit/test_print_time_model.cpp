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

TEST_CASE("PrintTimeModel: too little history leaves the slicer's number alone",
          "[print][time_model]") {
    const auto model = PrintTimeModel::fit(cold_jobs(2));
    CHECK(model.print_seconds(3600) == 3600);
    CHECK_FALSE(model.start_seconds(50.0f));
    CHECK(PrintTimeModel::fit(cold_jobs(20)).print_seconds(0) == 0);
}

TEST_CASE("PrintTimeModel: printing and start are learned apart, outliers and all",
          "[print][time_model]") {
    auto jobs = cold_jobs(30);
    jobs[25].print_duration += 20000.0; // ran on in a stalled print
    jobs[25].total_duration += 20000.0;
    jobs[27].total_duration += 30000.0; // paused overnight
    const auto model = PrintTimeModel::fit(jobs);
    CHECK(model.print_seconds(3600) == Catch::Approx(4000).margin(80));
    CHECK(*model.start_seconds(75.0f) == Catch::Approx(600).margin(5));
    CHECK(*model.start_seconds(35.0f) == Catch::Approx(440).margin(5));
}

TEST_CASE("PrintTimeModel: a purge on the print clock is not counted twice",
          "[print][time_model]") {
    const auto jobs = cold_jobs(20);
    std::vector<PrintTimeModel::TimedStart> starts;
    for (size_t i = 15; i < jobs.size(); ++i) { // this app's own clock stops after the purge
        const int prep = static_cast<int>(jobs[i].total_duration - jobs[i].print_duration) + 40;
        starts.push_back({static_cast<int64_t>(jobs[i].start_time) + prep, prep});
    }
    const int without = PrintTimeModel::fit(jobs).print_seconds(3600);
    CHECK(PrintTimeModel::fit(jobs, starts).print_seconds(3600) == without - 40);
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
