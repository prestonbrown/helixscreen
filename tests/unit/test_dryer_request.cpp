// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The dryer decisions every filament backend shares (include/dryer_request.h):
// request classification, the refusal it renders, the
// stop-and-restart request and the countdown to a known end. Pure: no I/O.

#include "dryer_request.h"

#include <limits>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kInf = std::numeric_limits<float>::infinity();

/// The ACE Pro's range.
constexpr DryerLimits kAcePro{35.0f, 55.0f, 720};
/// A 45..60 C unit with the seven-day ceiling.
constexpr DryerLimits kWeekUnit{45.0f, 60.0f, 10080};
/// No temperature bounds stated.
constexpr DryerLimits kUnbounded{0.0f, 0.0f, 10080};
/// A floor and no stated ceiling: judged against DryerInfo's default 70 C.
constexpr DryerLimits kFloorOnly{45.0f, 0.0f, 720};

struct Row {
    const char* name;
    DryerLimits limits;
    float temp_c;
    int duration_min;
    DryerRequestVerdict expected;
};

std::string describe(const DryerRequestVerdict& v) {
    const char* why = v.refusal == DryerRefusal::None          ? "accepted"
                      : v.refusal == DryerRefusal::Temperature ? "refused:temperature"
                                                               : "refused:duration";
    return std::string(why) + " " + std::to_string(v.temp_c) + "C " +
           std::to_string(v.duration_min) + "min";
}

} // namespace

TEST_CASE("classify_dryer_request: limits x requests", "[dryer_request]") {
    using R = DryerRefusal;
    const std::vector<Row> rows = {
        // The range is inclusive of both ends; an accepted request is sent as given.
        {"lowest temperature, shortest cycle", kAcePro, 35.0f, 1, {R::None, 35.0f, 1}},
        {"highest temperature, longest cycle", kAcePro, 55.0f, 720, {R::None, 55.0f, 720}},
        {"a fraction is sent as given", kAcePro, 45.7f, 240, {R::None, 45.7f, 240}},
        {"a seven-day ceiling", kWeekUnit, 55.0f, 10080, {R::None, 55.0f, 10080}},
        // Temperature is judged first.
        {"below the floor", kAcePro, 34.9f, 60, {R::Temperature, 34.9f, 60}},
        {"above the ceiling", kAcePro, 55.1f, 60, {R::Temperature, 55.1f, 60}},
        {"NaN temperature", kAcePro, kNaN, 60, {R::Temperature, kNaN, 60}},
        {"+inf temperature", kAcePro, kInf, 60, {R::Temperature, kInf, 60}},
        {"zero duration", kAcePro, 45.0f, 0, {R::Duration, 45.0f, 0}},
        {"past the longest cycle", kAcePro, 45.0f, 721, {R::Duration, 45.0f, 721}},
        {"both wrong names the temperature", kAcePro, 80.0f, 0, {R::Temperature, 80.0f, 0}},
        // A floor of 0 is unset; a missing ceiling is DryerInfo's default 70 C. A target
        // must still be a finite temperature above 0.
        {"unbounded takes the default ceiling", kUnbounded, 70.0f, 60, {R::None, 70.0f, 60}},
        {"unbounded refuses past the default ceiling",
         kUnbounded,
         70.1f,
         60,
         {R::Temperature, 70.1f, 60}},
        {"unbounded takes a low target", kUnbounded, 5.0f, 60, {R::None, 5.0f, 60}},
        {"unbounded refuses zero", kUnbounded, 0.0f, 60, {R::Temperature, 0.0f, 60}},
        {"unbounded refuses a negative target", kUnbounded, -5.0f, 60, {R::Temperature, -5.0f, 60}},
        {"unbounded refuses NaN", kUnbounded, kNaN, 60, {R::Temperature, kNaN, 60}},
        {"unbounded refuses +inf", kUnbounded, kInf, 60, {R::Temperature, kInf, 60}},
        {"no ceiling takes the default ceiling", kFloorOnly, 70.0f, 60, {R::None, 70.0f, 60}},
        {"no ceiling refuses past the default", kFloorOnly, 95.0f, 60, {R::Temperature, 95.0f, 60}},
        {"no ceiling keeps the floor", kFloorOnly, 44.0f, 60, {R::Temperature, 44.0f, 60}},
    };
    std::vector<std::string> mismatches;
    for (const Row& row : rows) {
        const auto got = classify_dryer_request(row.limits, row.temp_c, row.duration_min);
        if (!(got == row.expected)) {
            mismatches.push_back(std::string(row.name) + ": got " + describe(got) + ", expected " +
                                 describe(row.expected));
        }
    }
    std::string list;
    for (const auto& m : mismatches) {
        list += m + "\n";
    }
    INFO(list);
    CHECK(mismatches.empty());
}
