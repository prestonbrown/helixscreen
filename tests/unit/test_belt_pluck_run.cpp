// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_belt_pluck_run.cpp
 * @brief The pluck flow: quiet, taps, belt A, belt B, compare
 *
 * The real case streams the 2026-11-30 Voron session (tests/fixtures/belt_plucks/
 * voron_2026_11_30/) in the order a user would make it.
 */

#include "../../include/belt_pluck_run.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

namespace {

constexpr const char* kSession = "tests/fixtures/belt_plucks/voron_2026_11_30/";
constexpr size_t kBatch = 64;

std::vector<AccelSample> load(const std::string& name) {
    std::ifstream in(std::string(kSession) + name);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_accel_csv(ss.str());
}

float session_rate() {
    static const float rate = [] {
        const auto q = load("quiet.csv");
        return static_cast<float>(q.size() - 1) / (q.back().time - q.front().time);
    }();
    return rate;
}

/// Streams the clips in batches; returns how many pushes changed the snapshot.
int play(BeltPluckRun& run, const std::vector<std::string>& clips) {
    int changes = 0;
    for (const auto& c : clips) {
        const auto s = load(c);
        for (size_t i = 0; i < s.size(); i += kBatch) {
            AccelBatch b;
            b.samples.assign(s.begin() + static_cast<std::ptrdiff_t>(i),
                             s.begin() +
                                 static_cast<std::ptrdiff_t>(std::min(s.size(), i + kBatch)));
            changes += run.push(b, session_rate()) ? 1 : 0;
        }
    }
    return changes;
}

std::vector<std::string> plucks(const char* belt) {
    std::vector<std::string> out;
    for (int i = 1; i <= 6; ++i) {
        out.push_back(std::string(belt) + "_pluck_" + std::to_string(i) + ".csv");
    }
    return out;
}

} // namespace

TEST_CASE("BeltPluckRun reads both belts of the 2026-11-30 Voron and compares them",
          "[belt_tension][pluck_run][slow]") {
    BeltPluckRun run;
    play(run, {"quiet.csv", "quiet.csv"});
    REQUIRE(run.snapshot().phase == PluckPhase::TAPS);
    CHECK(run.snapshot().quiet_progress == 1.0f);

    // The Voron's toolhead rings nothing when tapped.
    play(run, {"tap_1.csv", "tap_2.csv", "tap_3.csv"});
    REQUIRE(run.snapshot().phase == PluckPhase::BELT_A);
    CHECK(run.snapshot().taps_heard == 3);
    CHECK(run.snapshot().toolhead_stiff);

    // Belt A, with the double knock among its plucks.
    auto a = plucks("a");
    a.insert(a.begin() + 3, "knock_4.csv");
    a.push_back("quiet.csv");
    play(run, a);
    const auto& sa = run.snapshot();
    REQUIRE(sa.reading.verdict == SeriesVerdict::GOOD);
    CHECK(sa.reading.frequency_hz == Catch::Approx(79.1f).margin(0.5f));
    CHECK(sa.heard == 7);
    REQUIRE(sa.chips.size() == 7);
    CHECK(sa.chips[3].kind == PluckChip::Kind::LEFT_OUT);
    CHECK(sa.chips[3].frequency_hz > 84.0f);
    CHECK(sa.chips[6].kind == PluckChip::Kind::KEPT);
    // The last pluck's spectrum peaks at its reading.
    REQUIRE_FALSE(sa.spectrum_level.empty());
    const auto top = std::max_element(sa.spectrum_level.begin(), sa.spectrum_level.end());
    const float peak_hz = sa.spectrum_hz[static_cast<size_t>(top - sa.spectrum_level.begin())];
    CHECK(sa.last_pluck_hz > 78.0f);
    CHECK(std::fabs(peak_hz - sa.last_pluck_hz) < 1.0f);

    REQUIRE(run.next());
    REQUIRE(run.snapshot().phase == PluckPhase::BELT_B);
    CHECK(run.snapshot().heard == 0);
    auto b = plucks("b");
    b.push_back("quiet.csv");
    play(run, b);
    REQUIRE(run.snapshot().reading.verdict == SeriesVerdict::GOOD);

    REQUIRE(run.next());
    const auto& done = run.snapshot();
    REQUIRE(done.phase == PluckPhase::COMPARE);
    CHECK(done.belt_a_hz == Catch::Approx(79.1f).margin(0.5f));
    CHECK(done.belt_b_hz == Catch::Approx(81.5f).margin(0.5f));
    REQUIRE(done.comparison.has_value());
    CHECK(done.comparison->verdict == BeltVerdict::CLOSE);
    CHECK(done.comparison->tighten == PluckBelt::A);
}

TEST_CASE("BeltPluckRun moves to the next belt only once this one reads",
          "[belt_tension][pluck_run][slow]") {
    BeltPluckRun run;
    play(run, {"quiet.csv", "quiet.csv"});
    run.skip_taps();
    REQUIRE(run.snapshot().phase == PluckPhase::BELT_A);
    CHECK_FALSE(run.snapshot().toolhead_learned);
    play(run, {"a_pluck_1.csv", "a_pluck_2.csv"});
    CHECK(run.snapshot().reading.verdict == SeriesVerdict::AGAIN);
    CHECK_FALSE(run.next());
    CHECK(run.snapshot().phase == PluckPhase::BELT_A);
    run.restart_belt();
    CHECK(run.snapshot().heard == 0);
}

TEST_CASE("BeltPluckRun starts the quiet recording over across dropped samples",
          "[belt_tension][pluck_run]") {
    BeltPluckRun run;
    const auto quiet = load("quiet.csv");
    AccelBatch half;
    half.samples.assign(quiet.begin(),
                        quiet.begin() + static_cast<std::ptrdiff_t>(quiet.size() / 2));
    run.push(half, session_rate());
    REQUIRE(run.snapshot().quiet_progress > 0.4f);
    AccelBatch broken;
    broken.errors = 1;
    run.push(broken, session_rate());
    CHECK(run.snapshot().quiet_progress == 0.0f);
    CHECK(run.snapshot().phase == PluckPhase::QUIET);
}

TEST_CASE("compare_pluck_belts names the lower belt to tighten", "[belt_tension][pluck_run]") {
    const auto matched = compare_pluck_belts(80.0f, 80.8f);
    CHECK(matched.verdict == BeltVerdict::MATCHED);
    CHECK_FALSE(matched.tighten.has_value());
    const auto close = compare_pluck_belts(79.1f, 81.5f);
    CHECK(close.verdict == BeltVerdict::CLOSE);
    CHECK(close.tighten == PluckBelt::A);
    CHECK(close.gap_hz == Catch::Approx(2.4f));
    const auto far = compare_pluck_belts(86.0f, 82.0f);
    CHECK(far.verdict == BeltVerdict::ADJUST);
    CHECK(far.tighten == PluckBelt::B);
    CHECK_FALSE(far.confirm_first);
}

TEST_CASE("compare_pluck_belts asks to confirm a gap wider than belts usually drift",
          "[belt_tension][pluck_run]") {
    // A free pulley (motors off) read 62.7 Hz on a belt that rings 70.5 Hz; a gap that
    // wide is worth a second pluck of both before anyone turns a tensioner.
    const auto wide = compare_pluck_belts(62.7f, 78.1f);
    CHECK(wide.verdict == BeltVerdict::ADJUST);
    CHECK(wide.tighten == PluckBelt::A);
    CHECK(wide.confirm_first);
    CHECK_FALSE(compare_pluck_belts(70.0f, 70.0f + kPluckConfirmHz).confirm_first);
    CHECK(compare_pluck_belts(70.0f, 70.1f + kPluckConfirmHz).confirm_first);
}
