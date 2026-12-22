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
#include "../../include/hann_windowed_signal.h"
#include "../../include/pluck_engine.h"
#include "belt_test_signals.h"

#include <algorithm>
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

TEST_CASE("fine_spectrum is the windowed signal's power at each bin, all three axes",
          "[belt_tension][pluck_engine]") {
    // Different lines on each axis, so a mixed-up axis or bin shows.
    auto s = ringing({{97.37f, 20.0f, 0.4f}});
    for (size_t i = 0; i < s.size(); ++i) {
        const float t = static_cast<float>(i) / kRate;
        s[i].x += 15.0f * std::sin(2.0f * static_cast<float>(M_PI) * 61.3f * t);
        s[i].z += 9.0f * std::sin(2.0f * static_cast<float>(M_PI) * 143.9f * t);
    }
    const FineSpectrum spec = fine_spectrum(s, kRate, 50.0f, 200.0f);
    REQUIRE(spec.power.size() > 100);
    CHECK(spec.step_hz <= kFineStepHz);

    std::vector<float> axis(s.size());
    auto windowed = [&](float AccelSample::*field) {
        for (size_t i = 0; i < s.size(); ++i) {
            axis[i] = s[i].*field;
        }
        return HannWindowedSignal(axis.data(), axis.size());
    };
    const HannWindowedSignal x = windowed(&AccelSample::x);
    const HannWindowedSignal y = windowed(&AccelSample::y);
    const HannWindowedSignal z = windowed(&AccelSample::z);
    // Every bin: the transform is split by bin residue, so a slip shows in one bin in many.
    double worst = 0.0;
    for (size_t k = 0; k < spec.power.size(); ++k) {
        const double omega = 2.0 * M_PI * spec.freq(k) / kRate;
        const double direct = x.power(omega) + y.power(omega) + z.power(omega);
        worst = std::max(worst, std::fabs(spec.power[k] - direct) / direct);
    }
    CHECK(worst < 1e-4);
}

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

TEST_CASE("read_pluck uses a quiet recording to tell a pluck from a fan",
          "[belt_tension][pluck_engine]") {
    // A faint pluck clears its own running median, but a fan on F and 2F shows it
    // no louder than what was already there.
    const auto faint = ringing({{95.0f, 2.0f, 0.4f}, {190.0f, 2.0f, 0.2f}});
    const auto faint_quiet =
        ringing({{95.0f, 2.0f, kSteady}, {190.0f, 2.0f, kSteady}}, 1.0f, kQuietSamples);
    const PluckBackground veto = learn_background(faint_quiet, kRate, 100.0f, kRingSamples);
    REQUIRE(veto.valid());
    CHECK(read_pluck(faint, kRate, 100.0f).clear);
    CHECK_FALSE(read_pluck(faint, kRate, 100.0f, &veto).clear);

    // A louder fan looks like a belt's F and 2F; the belt under it is still read.
    const std::vector<Line> fan{{95.0f, 20.0f, kSteady}, {190.0f, 20.0f, kSteady}};
    auto lines = fan;
    lines.push_back({88.0f, 8.0f, 0.4f});
    lines.push_back({176.0f, 8.0f, 0.2f});
    const auto pluck = ringing(lines);
    const PluckBackground background =
        learn_background(ringing(fan, 1.0f, kQuietSamples), kRate, 100.0f, kRingSamples);
    REQUIRE(background.valid());

    const PluckReading blind = read_pluck(pluck, kRate, 100.0f);
    CHECK_FALSE((blind.clear && std::fabs(blind.frequency_hz - 88.0f) < 0.5f));
    const PluckReading r = read_pluck(pluck, kRate, 100.0f, &background);
    REQUIRE(r.found);
    CHECK(r.clear);
    CHECK(r.frequency_hz == Catch::Approx(88.0f).margin(0.1f));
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

TEST_CASE("read_pluck tells a knock that dies fast from a pluck", "[belt_tension][pluck_engine]") {
    // A knock's click at twice it is clear of the noise but far under the tone: it
    // would pass the strength rule. The same lines ringing on are a belt and its pull.
    const auto knock = ringing({{90.0f, 40.0f, 0.06f}, {180.0f, 30.0f, 0.03f}});
    const auto belt = ringing({{90.0f, 40.0f, 0.4f}, {180.0f, 30.0f, 0.2f}});
    const PluckReading k = read_pluck(knock, kRate, 100.0f);
    const PluckReading b = read_pluck(belt, kRate, 100.0f);
    REQUIRE(k.found);
    REQUIRE(b.found);
    CHECK(k.twice_db >= kWeakDb);
    CHECK(k.knock);
    CHECK_FALSE(k.clear);
    CHECK_FALSE(b.knock);
    CHECK(b.clear);

    // A fast tone with its pull 12 to 20 dB under it: a knock by default, a pluck
    // where the session's plucks pull that weakly.
    const auto weak = ringing({{90.0f, 40.0f, 0.12f}, {180.0f, 20.0f, 0.06f}});
    const PluckReading strict = read_pluck(weak, kRate, 100.0f);
    REQUIRE(strict.found);
    INFO("tone " << strict.tone_db << " dB, twice " << strict.twice_db << " dB");
    REQUIRE(strict.tone_db - strict.twice_db > kPullGapDb);
    REQUIRE(strict.tone_db - strict.twice_db < 20.0f);
    CHECK(strict.knock);
    PluckHints hints;
    hints.pull_gap_db = 20.0f;
    const PluckReading wide = read_pluck(weak, kRate, 100.0f, nullptr, nullptr, hints);
    CHECK_FALSE(wide.knock);
    CHECK(wide.clear);
}

namespace {

constexpr const char* kSession = "voron_2026_11_30/";
constexpr float kSessionTarget = 100.0f;

/// The session's sample rate, from its longest recording: one sensor, one rate, so
/// every window shares the background's spectrum grid.
float session_rate() {
    static const float rate =
        fixture_sample_rate(load_fixture(std::string(kSession) + "quiet.csv"));
    return rate;
}

/// The ringing read_pluck is given for a session clip: from the onset (0.25 s into
/// each clip) plus the strike, for half a second.
std::vector<AccelSample> session_ring(const std::string& name) {
    const auto s = load_fixture(std::string(kSession) + name);
    const float rate = session_rate();
    const auto first = static_cast<size_t>((0.25f + 0.03f) * rate);
    const auto count = static_cast<size_t>(0.5f * rate);
    REQUIRE(s.size() >= first + count);
    return {s.begin() + static_cast<std::ptrdiff_t>(first),
            s.begin() + static_cast<std::ptrdiff_t>(first + count)};
}

PluckBackground session_background() {
    const float rate = session_rate();
    return learn_background(load_fixture(std::string(kSession) + "quiet.csv"), rate, kSessionTarget,
                            static_cast<size_t>(0.5f * rate));
}

} // namespace

TEST_CASE("read_pluck reads both belts of the 2026-11-30 Voron session",
          "[belt_tension][pluck_engine][slow]") {
    // A microphone heard belt A ring at 78 Hz. B was not checked by microphone; the
    // case pins that it reads above A, as it did by ear and by app. b_pluck_6 is the
    // deliberately weak pluck.
    const float rate = session_rate();
    const PluckBackground background = session_background();
    REQUIRE(background.valid());

    const auto read_all = [&](const char* belt, float lo, float hi) {
        std::vector<float> hz;
        for (int i = 1; i <= 6; ++i) {
            const std::string name = std::string(belt) + "_pluck_" + std::to_string(i) + ".csv";
            INFO("fixture " << name);
            const PluckReading reading =
                read_pluck(session_ring(name), rate, kSessionTarget, &background);
            CHECK(reading.clear);
            CHECK(reading.frequency_hz > lo);
            CHECK(reading.frequency_hz < hi);
            hz.push_back(reading.frequency_hz);
        }
        std::sort(hz.begin(), hz.end());
        return (hz[2] + hz[3]) / 2.0f;
    };
    const float a = read_all("a", 78.0f, 80.0f);
    const float b = read_all("b", 79.5f, 82.5f);
    CHECK(b - a > 1.0f);
}

TEST_CASE("read_pluck finds no belt in a toolhead tap or a frame knock",
          "[belt_tension][pluck_engine][slow]") {
    const float rate = session_rate();
    const PluckBackground background = session_background();
    REQUIRE(background.valid());
    for (const char* name : {"tap_1.csv", "tap_2.csv", "tap_3.csv", "tap_4.csv", "knock_1.csv",
                             "knock_2.csv", "knock_3.csv"}) {
        INFO("fixture " << name);
        CHECK_FALSE(read_pluck(session_ring(name), rate, kSessionTarget, &background).clear);
    }
}

TEST_CASE("read_pluck and fine_spectrum refuse degenerate input",
          "[belt_tension][pluck_engine][edge_case]") {
    const auto s = ringing({{90.0f, 20.0f, 0.4f}, {180.0f, 20.0f, 0.2f}});
    CHECK_FALSE(read_pluck({}, kRate, 100.0f).found);
    CHECK_FALSE(read_pluck(s, 0.0f, 100.0f).found);
    CHECK_FALSE(read_pluck(s, kRate, 0.0f).found);
    CHECK(fine_spectrum(s, kRate, 50.0f, 40.0f).empty());
    CHECK(fine_spectrum(s, kRate, 50.0f, 60.0f, 0.0f).empty());

    // A background for another target or window length is not this pluck's.
    const auto quiet = ringing({}, 1.0f, kQuietSamples);
    const PluckBackground other_target = learn_background(quiet, kRate, 120.0f, kRingSamples);
    const PluckBackground other_window = learn_background(quiet, kRate, 100.0f, kRingSamples / 2);
    REQUIRE(other_target.valid());
    REQUIRE(other_window.valid());
    CHECK_FALSE(read_pluck(s, kRate, 100.0f, &other_target).found);
    CHECK_FALSE(read_pluck(s, kRate, 100.0f, &other_window).found);
    CHECK_FALSE(learn_background(s, kRate, 100.0f, kQuietSamples).valid());
}

TEST_CASE("tap_lines learns the toolhead's damped line, not a belt the tap set ringing",
          "[belt_tension][pluck_engine]") {
    // The toolhead rings briefly at 50 Hz; the tap also set a belt ringing at 88 Hz,
    // which pulls at 176 Hz too and rings far longer.
    const auto tap = ringing({{50.0f, 60.0f, 0.08f}, {88.0f, 15.0f, 0.4f}, {176.0f, 15.0f, 0.2f}});
    const auto lines = tap_lines(tap, kRate, 100.0f);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].freq_hz == Catch::Approx(50.0f).margin(0.2f));
    CHECK(lines[0].tau_s > 0.0f);
    CHECK(lines[0].tau_s < kKnockTauS);
    CHECK(lines[0].guard_hz >= kTapGuardHz);
    CHECK(lines[0].guard_hz <= kGuardMaxHz);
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

TEST_CASE("learn_toolhead takes a sharp second line as a belt, a flat one as another mode",
          "[belt_tension][pluck_engine]") {
    auto has_line_near = [](const ToolheadPrint& p, float hz) {
        return std::any_of(p.lines.begin(), p.lines.end(),
                           [&](const ToolheadLine& l) { return std::fabs(l.freq_hz - hz) < 1.0f; });
    };
    // A short span rings its second line sharp of exactly twice: a belt, not learned.
    const auto belt = ringing({{90.0f, 60.0f, 0.2f}, {181.0f, 40.0f, 0.15f}});
    CHECK_FALSE(has_line_near(learn_toolhead({belt, belt, belt}, kRate, 100.0f), 90.0f));
    // A second line 1.5 Hz flat of twice is another mode: the toolhead's line stays.
    const auto toolhead = ringing({{90.0f, 60.0f, 0.2f}, {178.5f, 40.0f, 0.15f}});
    CHECK(has_line_near(learn_toolhead({toolhead, toolhead, toolhead}, kRate, 100.0f), 90.0f));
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
