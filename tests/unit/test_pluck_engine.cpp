// SPDX-License-Identifier: GPL-3.0-or-later

#include "belt_tension_types.h"
#include "belt_test_signals.h"
#include "pluck_aggregator.h"
#include "pluck_engine.h"

#include <cmath>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

// Belt tone from one pluck: F and 2F scored together, read to a fraction of a Hz
//
// The fixtures (tests/fixtures/belt_plucks/) pin the frequency a real pluck reads.
// They are ring-down clips with no quiet recording, so they cannot judge the
// strength rule against a real noise floor: synthetic signals check that rule,
// and only as a veto.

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

constexpr float kSteady = 1.0e6f;      ///< a tau that never decays: a fan
constexpr size_t kQuietSamples = 3091; ///< 1 s with nothing plucked

/// Hiss on all three axes plus decaying lines on Y, where the belt pulls.
std::vector<AccelSample> ringing(const std::vector<Line>& lines, float hiss = 1.0f,
                                 size_t count = kRingSamples) {
    test::Hiss rng;
    auto out = test::hiss_bed(count, hiss, kRate, rng);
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

TEST_CASE("read_pluck picks the belt's tone, or none, from synthetic rings",
          "[belt_tension][pluck_engine]") {
    enum class Expect { Tone, NotClear, NotFound };
    struct Row {
        const char* name;
        std::vector<Line> lines;
        float target;
        Expect expect;
        float hz;
        float margin;
        bool clear; ///< the tone must also read as clear
    };
    const Row rows[] = {
        // 97.37 Hz sits 0.03 Hz off the 0.1 Hz grid and between two 2 Hz bins.
        {"between spectrum steps",
         {{97.37f, 20.0f, 0.4f}, {194.74f, 20.0f, 0.2f}},
         100.0f,
         Expect::Tone,
         97.37f,
         0.05f,
         true},
        // The carriage feels the pull twice per swing, so 2F can be the louder line.
        {"twice the tone louder",
         {{86.0f, 6.0f, 0.3f}, {172.0f, 30.0f, 0.15f}},
         100.0f,
         Expect::Tone,
         86.0f,
         0.1f,
         false},
        // The toolhead's own line is louder than the belt and has nothing at 2F.
        {"beside a louder toolhead line",
         {{70.0f, 40.0f, 0.25f}, {82.0f, 12.0f, 0.3f}, {164.0f, 15.0f, 0.15f}},
         100.0f,
         Expect::Tone,
         82.0f,
         0.1f,
         false},
        {"hiss", {}, 100.0f, Expect::NotClear, 0.0f, 0.0f, false},
        // A knock rings the toolhead at one line; a belt always pulls at 2F too.
        {"lone line", {{90.0f, 30.0f, 0.15f}}, 100.0f, Expect::NotClear, 0.0f, 0.0f, false},
        // 164 is in the tone band and its own 2F outscores the faint tone, but 82 rings
        // far longer: 164 is the belt's pull.
        {"down an octave",
         {{82.0f, 2.0f, 0.5f}, {164.0f, 40.0f, 0.15f}, {328.0f, 20.0f, 0.07f}},
         110.0f,
         Expect::Tone,
         82.0f,
         0.2f,
         false},
        // A fast-dying frame line at 45 pairs with the belt at 90; 45 is no tone.
        {"up an octave from a frame line",
         {{45.0f, 20.0f, 0.06f}, {90.0f, 40.0f, 0.4f}, {180.0f, 2.0f, 0.2f}},
         80.0f,
         Expect::Tone,
         90.0f,
         0.2f,
         false},
        // A belt's tone outlasts its pull.
        {"tone dies before twice it",
         {{45.0f, 20.0f, 0.06f}, {90.0f, 5.0f, 0.4f}},
         80.0f,
         Expect::NotFound,
         0.0f,
         0.0f,
         false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const PluckReading r = read_pluck(ringing(row.lines), kRate, row.target);
        if (row.expect == Expect::NotClear) {
            CHECK_FALSE(r.clear);
        } else if (row.expect == Expect::NotFound) {
            CHECK_FALSE(r.found);
        } else {
            REQUIRE(r.found);
            CHECK(r.frequency_hz == Catch::Approx(row.hz).margin(row.margin));
            if (row.clear) {
                CHECK(r.clear);
            }
        }
    }
}

TEST_CASE("learn_background finds a fan's lines and nothing in hiss",
          "[belt_tension][pluck_engine]") {
    const auto fan =
        ringing({{95.0f, 20.0f, kSteady}, {190.0f, 10.0f, kSteady}}, 1.0f, kQuietSamples);
    const PluckBackground bg = learn_background(fan, kRate, 100.0f, kRingSamples);
    REQUIRE(bg.valid());
    REQUIRE(bg.lines.size() == 2);
    CHECK(bg.lines[0].freq_hz == Catch::Approx(95.0f).margin(0.3f));
    CHECK(bg.lines[1].freq_hz == Catch::Approx(190.0f).margin(0.3f));
    // The mask covers the line and a fan's wander, and stops well short of a belt
    // a few Hz away.
    CHECK(bg.steady[bg.noise.index(95.0f)]);
    CHECK(bg.steady[bg.noise.index(95.9f)]);
    CHECK_FALSE(bg.steady[bg.noise.index(99.0f)]);

    const PluckBackground hiss =
        learn_background(ringing({}, 1.0f, kQuietSamples), kRate, 100.0f, kRingSamples);
    REQUIRE(hiss.valid());
    CHECK(hiss.lines.empty());
}

TEST_CASE("hum_near_tone warns of a fan on the target or twice it",
          "[belt_tension][pluck_engine]") {
    const auto on_tone = ringing({{111.0f, 20.0f, kSteady}}, 1.0f, kQuietSamples);
    const auto on_twice = ringing({{219.0f, 20.0f, kSteady}}, 1.0f, kQuietSamples);
    const auto apart = ringing({{125.0f, 20.0f, kSteady}}, 1.0f, kQuietSamples);

    const auto hum1 = hum_near_tone(learn_background(on_tone, kRate, 110.0f, kRingSamples), 110.0f);
    REQUIRE(hum1.size() == 1);
    CHECK(hum1[0] == Catch::Approx(111.0f).margin(0.3f));
    CHECK(hum_near_tone(learn_background(on_twice, kRate, 110.0f, kRingSamples), 110.0f).size() ==
          1);
    CHECK(hum_near_tone(learn_background(apart, kRate, 110.0f, kRingSamples), 110.0f).empty());
}

TEST_CASE("read_pluck reads the reference Voron's recorded plucks",
          "[belt_tension][pluck_engine][slow]") {
    struct Row {
        const char* fixture;
        float lo; ///< 0: no clear tone
        float hi;
        bool at_110; ///< also read at the Voron's own 110 Hz target
    };
    // Each B clip has the 70 Hz toolhead line beside it. Alone, b_belt_82hz_2 can't
    // settle its octave at the 110 Hz target (the next case).
    const Row rows[] = {
        {"a_belt_86hz_1.csv", 85.5f, 87.0f, true},
        {"a_belt_86hz_2.csv", 85.5f, 87.0f, true},
        {"a_belt_86hz_3.csv", 85.5f, 87.0f, true},
        {"b_belt_82hz_1.csv", 80.5f, 83.5f, true},
        {"b_belt_82hz_2.csv", 80.5f, 83.5f, false},
        {"b_belt_82hz_3.csv", 80.5f, 83.5f, true},
        {"b_belt_82hz_hard_case.csv", 80.5f, 83.5f, true},
        {"weak_pluck_reject.csv", 0.0f, 0.0f, false},
    };
    for (const Row& row : rows) {
        const auto s = load_fixture(row.fixture);
        for (const float target : {100.0f, 110.0f}) {
            if (target == 110.0f && !row.at_110) {
                continue;
            }
            INFO("fixture " << row.fixture << " target " << target);
            const PluckReading r = read_pluck(s, fixture_sample_rate(s), target);
            if (row.lo == 0.0f) {
                CHECK_FALSE(r.clear);
                continue;
            }
            REQUIRE(r.found);
            CHECK(r.frequency_hz > row.lo);
            CHECK(r.frequency_hz < row.hi);
        }
    }
}

TEST_CASE("read_pluck settles a tie between a tone and its octave by the belt's last reading",
          "[belt_tension][pluck_engine]") {
    // At the 110 Hz target, b_belt_82hz_2's tone is too faint in each half of the window
    // to time, and 164 and 328 Hz pair up like a tone and twice it.
    const auto s = load_fixture("b_belt_82hz_2.csv");
    const float rate = fixture_sample_rate(s);
    const PluckReading alone = read_pluck(s, rate, 110.0f);
    REQUIRE(alone.found);
    CHECK(alone.frequency_hz > 160.0f);
    PluckHints hints;
    hints.prev_hz = 81.5f;
    const PluckReading near = read_pluck(s, rate, 110.0f, nullptr, nullptr, hints);
    REQUIRE(near.found);
    CHECK(near.frequency_hz > 80.5f);
    CHECK(near.frequency_hz < 83.5f);
    hints.prev_hz = 160.0f;
    CHECK(read_pluck(s, rate, 110.0f, nullptr, nullptr, hints).frequency_hz > 160.0f);
}

TEST_CASE("learn_toolhead keeps the line most taps rang and counts the tap that missed it",
          "[belt_tension][pluck_engine]") {
    const auto spot = ringing({{70.0f, 60.0f, 0.12f}, {150.0f, 30.0f, 0.1f}});
    const auto elsewhere = ringing({{120.0f, 60.0f, 0.12f}});
    const auto print = learn_toolhead({spot, elsewhere, spot, spot, spot}, kRate, 100.0f);
    REQUIRE(print.valid());
    CHECK(print.good == 4);
    CHECK(print.bad == 1);
    CHECK(print.soft == 0);
    CHECK(print.lines.front().freq_hz == Catch::Approx(70.0f).margin(0.2f));
    CHECK(print.lines.size() == 2);
}

TEST_CASE("read_pluck reads past a toolhead line the taps learned",
          "[belt_tension][pluck_engine]") {
    // The toolhead rings far louder than a gentle pluck. Its line has nothing at twice
    // it, but stands so high that it alone outscores the belt's pair until the taps
    // say it is the toolhead's.
    const auto tap = ringing({{70.0f, 300.0f, 0.25f}});
    const auto print = learn_toolhead({tap, tap, tap}, kRate, 100.0f);
    REQUIRE(print.valid());
    const auto pluck = ringing({{70.0f, 300.0f, 0.25f}, {82.0f, 6.0f, 0.4f}, {164.0f, 6.0f, 0.2f}});

    CHECK(read_pluck(pluck, kRate, 100.0f).frequency_hz == Catch::Approx(70.0f).margin(0.3f));
    const PluckReading r = read_pluck(pluck, kRate, 100.0f, nullptr, &print);
    REQUIRE(r.found);
    CHECK(r.clear);
    // The toolhead line's skirt pulls the peak a few tenths toward it.
    CHECK(r.frequency_hz == Catch::Approx(82.0f).margin(0.5f));
}

namespace {

PluckAggregator series(std::initializer_list<float> plucks, float other_hz = 0.0f) {
    PluckAggregator agg;
    agg.set_other_belt(other_hz);
    for (const float f : plucks) {
        agg.add(f);
    }
    return agg;
}

} // namespace

TEST_CASE("PluckAggregator turns a series of plucks into a verdict",
          "[belt_tension][pluck_aggregate]") {
    using V = SeriesVerdict;
    using D = SeriesDrop;
    struct Row {
        const char* name;
        std::initializer_list<float> plucks;
        V verdict;
        size_t used; ///< 0: no group formed, not checked
        float hz;    ///< 0: no reading
        std::initializer_list<std::pair<int, D>> drops;
    };
    const Row rows[] = {
        {"nothing plucked", {}, V::AGAIN, 0, 0.0f, {}},
        {"two are not enough", {79.0f, 79.2f}, V::AGAIN, 0, 0.0f, {}},
        {"three agree", {79.0f, 79.2f, 79.4f}, V::GOOD, 3, 79.2f, {}},
        // A double knock reads as a clear 86.4 Hz among a belt's plucks at 79.
        {"far reading", {79.1f, 79.0f, 86.4f, 79.2f, 79.1f}, V::GOOD, 4, 79.1f, {{2, D::APART}}},
        // 1.5 Hz off: within kSpanShare of the group, beyond kSpreadHz of its median.
        {"one stray", {80.0f, 80.1f, 81.5f, 80.2f, 80.0f}, V::GOOD, 0, 80.075f, {{2, D::STRAY}}},
        {"two strays", {80.0f, 80.1f, 81.5f, 80.2f, 78.6f}, V::SPREAD, 0, 0.0f, {}},
        {"no majority group", {70.0f, 75.0f, 80.0f, 85.0f}, V::SPANS, 0, 0.0f, {}},
        // A belt just tensioned settles: the earliest plucks count least.
        {"latest that agree",
         {80.0f, 80.1f, 80.2f, 80.3f, 80.4f, 80.5f, 80.6f},
         V::GOOD,
         PluckAggregator::kUseLast,
         80.4f,
         {{0, D::EARLIER}, {1, D::EARLIER}, {2, D::NONE}}},
        {"settled after a low start",
         {78.0f, 78.5f, 80.0f, 80.1f, 80.2f, 80.1f, 80.0f},
         V::GOOD,
         0,
         80.08f,
         {{0, D::EARLIER}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto r = series(row.plucks).reading();
        REQUIRE(r.verdict == row.verdict);
        if (row.used) {
            CHECK(r.used == row.used);
        }
        CHECK(r.frequency_hz == Catch::Approx(row.hz).margin(0.01f));
        for (const auto& [index, drop] : row.drops) {
            CHECK(r.drops[index] == drop);
        }
    }
}

TEST_CASE("PluckAggregator refuses the other belt ringing along",
          "[belt_tension][pluck_aggregate]") {
    const auto with = series({79.0f, 79.2f, 81.4f}, 81.5f).reading();
    CHECK(with.drops[2] == SeriesDrop::OTHER_BELT);
    CHECK(with.verdict == SeriesVerdict::AGAIN);
    // Near the other belt but among this belt's own plucks: this belt.
    const auto among = series({81.2f, 81.4f, 81.3f}, 81.5f).reading();
    CHECK(among.verdict == SeriesVerdict::GOOD);
    CHECK(among.used == 3);
}
