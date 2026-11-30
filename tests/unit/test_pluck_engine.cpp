// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_pluck_engine.cpp
 * @brief Belt tone from one pluck: F and 2F scored together, read to a fraction of a Hz
 *
 * The fixtures (tests/fixtures/belt_plucks/) pin the frequency a real pluck reads.
 * They are ring-down clips with no quiet recording, so they cannot judge the
 * strength rule against a real noise floor: synthetic signals check that rule,
 * and only as a veto.
 */

#include "../../include/belt_tension_types.h"
#include "../../include/pluck_engine.h"
#include "belt_test_signals.h"

#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

namespace {

constexpr float kRate = 3091.0f;
constexpr size_t kRingSamples = 1545; // 0.5 s, the fixtures' length

std::vector<AccelSample> load_fixture(const std::string& name) {
    std::ifstream in("tests/fixtures/belt_plucks/" + name);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_accel_csv(ss.str());
}

float fixture_sample_rate(const std::vector<AccelSample>& s) {
    REQUIRE(s.size() > 1);
    const float span = s.back().time - s.front().time;
    REQUIRE(span > 0.0f);
    return static_cast<float>(s.size() - 1) / span;
}

struct Line {
    float freq_hz;
    float amplitude;
    float tau_s; ///< decay to 1/e
};

/// Hiss on all three axes plus decaying lines on Y, where the belt pulls.
std::vector<AccelSample> ringing(const std::vector<Line>& lines, float hiss = 1.0f) {
    test::Hiss rng;
    auto out = test::hiss_bed(kRingSamples, hiss, kRate, rng);
    for (size_t i = 0; i < out.size(); ++i) {
        const float t = static_cast<float>(i) / kRate;
        for (const auto& l : lines) {
            out[i].y += l.amplitude * std::exp(-t / l.tau_s) *
                        std::sin(2.0f * static_cast<float>(M_PI) * l.freq_hz * t);
        }
    }
    return out;
}

} // namespace

TEST_CASE("read_pluck places a belt tone between spectrum steps", "[belt_tension][pluck_engine]") {
    // 97.37 Hz sits 0.03 Hz off the 0.1 Hz grid and between two 2 Hz bins.
    const auto s = ringing({{97.37f, 20.0f, 0.4f}, {194.74f, 20.0f, 0.2f}});
    const PluckReading r = read_pluck(s, kRate, 100.0f);
    REQUIRE(r.found);
    CHECK(r.clear);
    CHECK(r.frequency_hz == Catch::Approx(97.37f).margin(0.05f));
}

TEST_CASE("read_pluck reads the tone when twice the tone is louder",
          "[belt_tension][pluck_engine]") {
    // The carriage feels the pull twice per swing: on belt A of the reference Voron,
    // 2F is the louder line. Its tone is still F.
    const auto s = ringing({{86.0f, 6.0f, 0.3f}, {172.0f, 30.0f, 0.15f}});
    const PluckReading r = read_pluck(s, kRate, 100.0f);
    REQUIRE(r.found);
    CHECK(r.frequency_hz == Catch::Approx(86.0f).margin(0.1f));
}

TEST_CASE("read_pluck reads the belt beside a louder line with nothing at twice it",
          "[belt_tension][pluck_engine]") {
    // The toolhead rings at its own line, louder than the belt and 12 Hz away, as
    // the 70 Hz line does beside belt B in the fixtures. It has no line at 2F.
    const auto s = ringing({{70.0f, 40.0f, 0.25f}, {82.0f, 12.0f, 0.3f}, {164.0f, 15.0f, 0.15f}});
    const PluckReading r = read_pluck(s, kRate, 100.0f);
    REQUIRE(r.found);
    CHECK(r.frequency_hz == Catch::Approx(82.0f).margin(0.1f));
}

TEST_CASE("read_pluck finds no clear tone in hiss", "[belt_tension][pluck_engine]") {
    const auto s = ringing({});
    const PluckReading r = read_pluck(s, kRate, 100.0f);
    CHECK_FALSE(r.clear);
}

TEST_CASE("read_pluck refuses a lone line with nothing at twice it",
          "[belt_tension][pluck_engine]") {
    // A knock rings the toolhead at one line; a belt always pulls at 2F too.
    const auto s = ringing({{90.0f, 30.0f, 0.15f}});
    const PluckReading r = read_pluck(s, kRate, 100.0f);
    CHECK_FALSE(r.clear);
}

TEST_CASE("read_pluck judges strength against a quiet recording when given one",
          "[belt_tension][pluck_engine]") {
    // A faint pluck clears its own running median, but a quiet recording with a
    // line on F and 2F (a fan) shows it no louder than what was already there.
    const auto pluck = ringing({{95.0f, 2.0f, 0.4f}, {190.0f, 2.0f, 0.2f}});
    const auto quiet = ringing({{95.0f, 2.0f, 100.0f}, {190.0f, 2.0f, 100.0f}});
    float lo = 0.0f, hi = 0.0f;
    pluck_spectrum_band(100.0f, &lo, &hi);
    const FineSpectrum background = fine_spectrum(quiet, kRate, lo, hi);
    REQUIRE_FALSE(background.empty());

    CHECK(read_pluck(pluck, kRate, 100.0f).clear);
    CHECK_FALSE(read_pluck(pluck, kRate, 100.0f, &background.power).clear);
}

TEST_CASE("read_pluck reads belt A of the reference Voron at 86 Hz",
          "[belt_tension][pluck_engine]") {
    for (const char* name : {"a_belt_86hz_1.csv", "a_belt_86hz_2.csv", "a_belt_86hz_3.csv"}) {
        INFO("fixture " << name);
        const auto s = load_fixture(name);
        const PluckReading r = read_pluck(s, fixture_sample_rate(s), 100.0f);
        REQUIRE(r.found);
        CHECK(r.frequency_hz > 85.5f);
        CHECK(r.frequency_hz < 87.0f);
    }
}

TEST_CASE("read_pluck reads belt B of the reference Voron at 82 Hz",
          "[belt_tension][pluck_engine]") {
    // Each has the 70 Hz toolhead line beside it; in two the tone barely stands
    // out and twice the tone carries the reading.
    for (const char* name : {"b_belt_82hz_1.csv", "b_belt_82hz_2.csv", "b_belt_82hz_3.csv",
                             "b_belt_82hz_hard_case.csv"}) {
        INFO("fixture " << name);
        const auto s = load_fixture(name);
        const PluckReading r = read_pluck(s, fixture_sample_rate(s), 100.0f);
        REQUIRE(r.found);
        CHECK(r.frequency_hz > 80.5f);
        CHECK(r.frequency_hz < 83.5f);
    }
}

TEST_CASE("read_pluck finds no clear tone in the weak-pluck fixture",
          "[belt_tension][pluck_engine]") {
    const auto s = load_fixture("weak_pluck_reject.csv");
    CHECK_FALSE(read_pluck(s, fixture_sample_rate(s), 100.0f).clear);
}

TEST_CASE("read_pluck and fine_spectrum refuse degenerate input",
          "[belt_tension][pluck_engine][edge_case]") {
    const auto s = ringing({{90.0f, 20.0f, 0.4f}, {180.0f, 20.0f, 0.2f}});
    CHECK_FALSE(read_pluck({}, kRate, 100.0f).found);
    CHECK_FALSE(read_pluck(s, 0.0f, 100.0f).found);
    CHECK_FALSE(read_pluck(s, kRate, 0.0f).found);
    CHECK(fine_spectrum(s, kRate, 50.0f, 40.0f).empty());
    CHECK(fine_spectrum(s, kRate, 50.0f, 60.0f, 0.0f).empty());

    // A noise spectrum of another size is not this spectrum's: no reading.
    const std::vector<float> wrong(7, 1.0f);
    CHECK_FALSE(read_pluck(s, kRate, 100.0f, &wrong).found);
}
