// SPDX-License-Identifier: GPL-3.0-or-later
#include "motor_ripple_analysis.h"
#include "motor_ripple_plan.h"

#include <cmath>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::calibration;
using namespace helix::calibration::ripple;
using Catch::Approx;

namespace {

constexpr float kTwoPi = 6.2831853f;

struct Tone {
    float freq_hz;
    float amp_x;
    float amp_y;
};

// A capture of `seconds` at `rate`, the tones summed with 1% white noise, and
// optional near-silence of `quiet_s` at each end.
std::vector<AccelSample> capture(float rate, float seconds, const std::vector<Tone>& tones,
                                 float quiet_s = 0.0f) {
    std::mt19937 rng(7);
    std::normal_distribution<float> noise(0.0f, 6.0f);
    const int quiet = static_cast<int>(quiet_s * rate);
    const int moving = static_cast<int>(seconds * rate);
    std::vector<AccelSample> out;
    for (int i = 0; i < moving + 2 * quiet; ++i) {
        const float t = static_cast<float>(i) / rate;
        AccelSample s{t, noise(rng) * 0.1f, noise(rng) * 0.1f, 9810.0f + noise(rng) * 0.1f};
        if (i >= quiet && i < quiet + moving) {
            for (const auto& tone : tones) {
                const float ph = kTwoPi * tone.freq_hz * t;
                s.x += tone.amp_x * std::sin(ph) + noise(rng);
                s.y += tone.amp_y * std::sin(ph);
            }
        }
        out.push_back(s);
    }
    return out;
}

std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/motor_ripple/";
    }
    return "tests/fixtures/motor_ripple/";
}

/// One motor's sweep from the spike fixtures (per-speed r1/r2/r4, null above the ceiling).
MotorSweep load_sweep(const std::string& file, const std::string& motor) {
    std::ifstream f(fixture_dir() + file);
    REQUIRE(f.is_open());
    const auto j = nlohmann::json::parse(f, nullptr, false);
    REQUIRE_FALSE(j.is_discarded());
    MotorSweep sweep;
    sweep.motor = motor == "stepper_x" ? MotorId::StepperX : MotorId::StepperY;
    for (const auto& row : j["motors"][motor]) {
        SpeedResult r;
        r.speed_mm_s = row["speed"].get<float>();
        const char* keys[] = {"r1", "r2", "r4"};
        for (size_t k = 0; k < 3; ++k) {
            if (!row[keys[k]].is_null()) {
                r.ripple[k] = row[keys[k]].get<float>();
            }
        }
        sweep.speeds.push_back(r);
    }
    return sweep;
}

void check_band(const RippleBand& b, float lo, float hi, int harmonic) {
    CHECK(b.lo_mm_s == Approx(lo).margin(0.2f));
    CHECK(b.hi_mm_s == Approx(hi).margin(0.2f));
    CHECK(b.harmonic == harmonic);
}

constexpr const char* kVoron = "voron24_tmc2240_adxl345.json";

} // namespace

TEST_CASE("idle stretches at either end of a capture do not dilute the ripple",
          "[ripple][analysis]") {
    const float f1 = ripple_freq_hz(172.5f, 1, 0.8f);
    const auto plain =
        analyze_capture(capture(3200.0f, 3.0f, {{f1, 800.0f, 0.0f}}), 3200.0f, 172.5f, 0.8f);
    const auto padded =
        analyze_capture(capture(3200.0f, 3.0f, {{f1, 800.0f, 0.0f}}, 0.5f), 3200.0f, 172.5f, 0.8f);
    REQUIRE(padded.ripple[0].has_value());
    CHECK(*padded.ripple[0] == Approx(800.0f).epsilon(0.05));
    // A second of silence is about 50 frames; only the few that straddle an
    // edge (up to 4 per edge at quarter-frame hops) carry motion and count.
    CHECK(padded.frames_used <= plain.frames_used + 8);
}

TEST_CASE("bands from both motors merge, and advice steps just outside them", "[ripple][bands]") {
    auto all = find_bands(load_sweep(kVoron, "stepper_x"), 0.8f);
    const auto y = find_bands(load_sweep(kVoron, "stepper_y"), 0.8f);
    all.insert(all.end(), y.begin(), y.end());
    const auto merged = merge_bands(all);
    REQUIRE(merged.size() == 4);
    check_band(merged[1], 77.0f, 97.0f, 2);
    CHECK(band_containing(merged, 86.0f) != nullptr);
    CHECK(band_containing(merged, 100.0f) == nullptr);
    CHECK(nearest_clear_speed(merged, 86.0f, true) == 76);
    CHECK(nearest_clear_speed(merged, 86.0f, false) == 97); // the band ends at 96.95
    CHECK(nearest_clear_speed(merged, 120.0f, true) == 113);
    CHECK(nearest_clear_speed(merged, 170.0f, false) == 180);
    RippleBand top;
    top.lo_mm_s = 290.0f;
    top.hi_mm_s = 300.0f;
    CHECK_FALSE(nearest_clear_speed({top}, 295.0f, false).has_value());
    // A band edge too large for a float step to move past still ends the search.
    RippleBand huge;
    huge.lo_mm_s = 10.0f;
    huge.hi_mm_s = 1.0e9f;
    CHECK_FALSE(nearest_clear_speed({huge}, 50.0f, false).has_value());
}
