// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The dryer decisions every filament backend shares (include/dryer_request.h):
// request classification under each policy, the refusal it renders, the
// stop-and-restart request and the countdown to a known end. Pure: no I/O.

#include "ams_dryer.h"
#include "dryer_request.h"

#include <limits>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kInf = std::numeric_limits<float>::infinity();

/// The ACE Pro's range, which ACE, MultiACE and AFC refuse against.
constexpr DryerLimits kAcePro{35.0f, 55.0f, 720};
/// A clamping unit with a 45..60 C range and the seven-day ceiling.
constexpr DryerLimits kClampUnit{45.0f, 60.0f, 10080};
/// No temperature bounds stated.
constexpr DryerLimits kUnbounded{0.0f, 0.0f, 10080};

constexpr auto kRefuse = DryerRequestPolicy::Refuse;
constexpr auto kClamp = DryerRequestPolicy::Clamp;

struct Row {
    const char* name;
    DryerLimits limits;
    DryerRequestPolicy policy;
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

TEST_CASE("classify_dryer_request: limits x requests x policy", "[dryer_request]") {
    using R = DryerRefusal;
    const std::vector<Row> rows = {
        // Refuse: the range is inclusive of both ends, temperature judged first.
        {"refuse: lowest temperature, shortest cycle",
         kAcePro,
         kRefuse,
         35.0f,
         1,
         {R::None, 35.0f, 1}},
        {"refuse: highest temperature, longest cycle",
         kAcePro,
         kRefuse,
         55.0f,
         720,
         {R::None, 55.0f, 720}},
        {"refuse: mid range", kAcePro, kRefuse, 45.0f, 240, {R::None, 45.0f, 240}},
        {"refuse: a fraction is sent as given",
         kAcePro,
         kRefuse,
         45.7f,
         240,
         {R::None, 45.7f, 240}},
        {"refuse: below the floor", kAcePro, kRefuse, 34.9f, 60, {R::Temperature, 34.9f, 60}},
        {"refuse: above the ceiling", kAcePro, kRefuse, 55.1f, 60, {R::Temperature, 55.1f, 60}},
        {"refuse: zero temperature", kAcePro, kRefuse, 0.0f, 60, {R::Temperature, 0.0f, 60}},
        {"refuse: negative temperature", kAcePro, kRefuse, -5.0f, 60, {R::Temperature, -5.0f, 60}},
        {"refuse: NaN temperature", kAcePro, kRefuse, kNaN, 60, {R::Temperature, kNaN, 60}},
        {"refuse: +inf temperature", kAcePro, kRefuse, kInf, 60, {R::Temperature, kInf, 60}},
        {"refuse: -inf temperature", kAcePro, kRefuse, -kInf, 60, {R::Temperature, -kInf, 60}},
        {"refuse: zero duration", kAcePro, kRefuse, 45.0f, 0, {R::Duration, 45.0f, 0}},
        {"refuse: negative duration", kAcePro, kRefuse, 45.0f, -1, {R::Duration, 45.0f, -1}},
        {"refuse: past the longest cycle", kAcePro, kRefuse, 45.0f, 721, {R::Duration, 45.0f, 721}},
        {"refuse: both wrong names the temperature",
         kAcePro,
         kRefuse,
         80.0f,
         0,
         {R::Temperature, 80.0f, 0}},
        {"refuse: NaN with a bad duration names the temperature",
         kAcePro,
         kRefuse,
         kNaN,
         0,
         {R::Temperature, kNaN, 0}},
        // Refuse reads a bound of 0 literally: only 0 C is in range.
        {"refuse: unbounded accepts only zero", kUnbounded, kRefuse, 0.0f, 60, {R::None, 0.0f, 60}},
        {"refuse: unbounded refuses a real target",
         kUnbounded,
         kRefuse,
         50.0f,
         60,
         {R::Temperature, 50.0f, 60}},

        // Clamp: never refuses.
        {"clamp: in range passes", kClampUnit, kClamp, 55.0f, 120, {R::None, 55.0f, 120}},
        {"clamp: above the ceiling drops to it",
         kClampUnit,
         kClamp,
         70.0f,
         30,
         {R::None, 60.0f, 30}},
        {"clamp: below the floor rises to it", kClampUnit, kClamp, 30.0f, 60, {R::None, 45.0f, 60}},
        {"clamp: negative temperature rises to the floor",
         kClampUnit,
         kClamp,
         -5.0f,
         60,
         {R::None, 45.0f, 60}},
        {"clamp: +inf drops to the ceiling", kClampUnit, kClamp, kInf, 60, {R::None, 60.0f, 60}},
        {"clamp: -inf rises to the floor", kClampUnit, kClamp, -kInf, 60, {R::None, 45.0f, 60}},
        {"clamp: NaN passes through", kClampUnit, kClamp, kNaN, 60, {R::None, kNaN, 60}},
        {"clamp: past the ceiling holds at it",
         kClampUnit,
         kClamp,
         55.0f,
         999999,
         {R::None, 55.0f, 10080}},
        {"clamp: the ceiling itself", kClampUnit, kClamp, 55.0f, 10080, {R::None, 55.0f, 10080}},
        {"clamp: zero duration rises to one minute",
         kClampUnit,
         kClamp,
         55.0f,
         0,
         {R::None, 55.0f, 1}},
        {"clamp: negative duration rises to one minute",
         kClampUnit,
         kClamp,
         55.0f,
         -5,
         {R::None, 55.0f, 1}},
        // A bound of 0 is unset under Clamp.
        {"clamp: unbounded leaves a hot target",
         kUnbounded,
         kClamp,
         95.0f,
         60,
         {R::None, 95.0f, 60}},
        {"clamp: unbounded leaves a negative target",
         kUnbounded,
         kClamp,
         -5.0f,
         60,
         {R::None, -5.0f, 60}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto got =
            classify_dryer_request(row.limits, row.temp_c, row.duration_min, row.policy);
        INFO("got " << describe(got) << ", expected " << describe(row.expected));
        CHECK(got == row.expected);
    }
}

TEST_CASE("DryerLimits::of reads a dryer's range", "[dryer_request]") {
    DryerInfo d;
    d.min_temp_c = 40.0f;
    d.max_temp_c = 80.0f;
    d.max_duration_min = 1440;
    const DryerLimits l = DryerLimits::of(d);
    CHECK(l.min_temp_c == 40.0f);
    CHECK(l.max_temp_c == 80.0f);
    CHECK(l.max_duration_min == 1440);
}

TEST_CASE("dryer_refusal_error names the range a refusing backend shows", "[dryer_request]") {
    const auto cold = classify_dryer_request(kAcePro, 34.9f, 60, kRefuse);
    const AmsError t = dryer_refusal_error(cold, kAcePro);
    CHECK(t.result == AmsResult::COMMAND_FAILED);
    CHECK(t.technical_msg == "Temperature out of range: 34.900002");
    CHECK(t.user_msg == "Invalid temperature");
    CHECK(t.suggestion == "Set temperature between 35°C and 55°C");

    const auto long_cycle = classify_dryer_request(kAcePro, 45.0f, 721, kRefuse);
    const AmsError d = dryer_refusal_error(long_cycle, kAcePro);
    CHECK(d.result == AmsResult::COMMAND_FAILED);
    CHECK(d.technical_msg == "Duration out of range: 721");
    CHECK(d.user_msg == "Invalid duration");
    CHECK(d.suggestion == "Set duration between 1 and 720 minutes");

    CHECK(dryer_refusal_error(classify_dryer_request(kAcePro, 45.0f, 60, kRefuse), kAcePro)
              .success());
}

TEST_CASE("restart_request keeps the cycle's target and what is left of it", "[dryer_request]") {
    DryerInfo running;
    running.target_temp_c = 50.0f;
    running.duration_min = 240;
    running.remaining_min = 90;

    // Explicit values win.
    CHECK(restart_request(running, 45.0f, 120) == std::pair<float, int>{45.0f, 120});
    // A negative temperature keeps the target; a negative duration keeps the time left.
    CHECK(restart_request(running, -1.0f, 120) == std::pair<float, int>{50.0f, 120});
    CHECK(restart_request(running, 45.0f, -1) == std::pair<float, int>{45.0f, 90});
    // No remaining time reported: the session length stands in.
    running.remaining_min = 0;
    CHECK(restart_request(running, -1.0f, -1) == std::pair<float, int>{50.0f, 240});
    // Zero is a value, not "keep".
    CHECK(restart_request(running, 0.0f, 0) == std::pair<float, int>{0.0f, 0});
}

namespace {

/// Records what restart_drying asks of a dryer. Stopping clears the cycle's time left,
/// so a restart that read the state before the stop would restart on 90 minutes.
class RecordingDryer : public IDryer {
  public:
    DryerInfo info;
    AmsError stop_result = AmsErrorHelper::success();
    std::vector<std::string> calls;

    DryerInfo get_dryer_info(int unit) const override {
        (void)unit;
        return info;
    }
    AmsError start_drying(float temp_c, int duration_min, int fan_pct, int unit) override {
        calls.push_back("start " + std::to_string(static_cast<int>(temp_c)) + " " +
                        std::to_string(duration_min) + " fan " + std::to_string(fan_pct) +
                        " unit " + std::to_string(unit));
        return AmsErrorHelper::success();
    }
    AmsError stop_drying(int unit) override {
        calls.push_back("stop unit " + std::to_string(unit));
        if (stop_result.success()) {
            info.remaining_min = 0;
        }
        return stop_result;
    }
};

} // namespace

TEST_CASE("restart_drying stops, then restarts on the state after the stop", "[dryer_request]") {
    RecordingDryer dryer;
    dryer.info.target_temp_c = 50.0f;
    dryer.info.duration_min = 240;
    dryer.info.remaining_min = 90;

    REQUIRE(restart_drying(dryer, -1.0f, -1, 30, 2).success());
    CHECK(dryer.calls == std::vector<std::string>{"stop unit 2", "start 50 240 fan 30 unit 2"});

    SECTION("a refused stop starts nothing and returns the stop's error") {
        dryer.calls.clear();
        dryer.stop_result = AmsError(AmsResult::NOT_SUPPORTED, "no dryer");
        const AmsError err = restart_drying(dryer, 45.0f, 60, -1, 0);
        CHECK(err.result == AmsResult::NOT_SUPPORTED);
        CHECK(err.technical_msg == "no dryer");
        CHECK(dryer.calls == std::vector<std::string>{"stop unit 0"});
    }
}

TEST_CASE("dryer_countdown counts whole minutes down to the end", "[dryer_request]") {
    constexpr std::time_t kNow = 1'700'000'000;
    struct Case {
        std::time_t seconds_left;
        int remaining_min;
        bool running;
    };
    const Case cases[] = {
        {1800, 30, true}, {1799, 29, true}, {60, 1, true},    {59, 0, false},
        {0, 0, false},    {-59, 0, false},  {-120, 0, false},
    };
    for (const Case& c : cases) {
        INFO("seconds left " << c.seconds_left);
        const DryerCountdown got = dryer_countdown(kNow + c.seconds_left, kNow);
        CHECK(got.remaining_min == c.remaining_min);
        CHECK(got.running == c.running);
    }
}
