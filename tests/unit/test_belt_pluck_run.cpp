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

} // namespace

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

TEST_CASE("compare_pluck_belts gives the verdict, the belt to tighten and whether to confirm",
          "[belt_tension][pluck_run]") {
    struct Row {
        float a_hz, b_hz;
        BeltVerdict verdict;
        std::optional<PluckBelt> tighten;
        bool confirm_first;
    };
    // 62.7 Hz is a free pulley (motors off) on a belt that rings 70.5 Hz: a gap that wide
    // is worth a second pluck of both before anyone turns a tensioner.
    const Row row =
        GENERATE(Row{80.0f, 80.8f, BeltVerdict::MATCHED, std::nullopt, false},
                 Row{79.1f, 81.5f, BeltVerdict::CLOSE, PluckBelt::A, false},
                 Row{86.0f, 82.0f, BeltVerdict::ADJUST, PluckBelt::B, false},
                 Row{62.7f, 78.1f, BeltVerdict::ADJUST, PluckBelt::A, true},
                 Row{70.0f, 70.0f + kPluckConfirmHz, BeltVerdict::ADJUST, PluckBelt::A, false},
                 Row{70.0f, 70.1f + kPluckConfirmHz, BeltVerdict::ADJUST, PluckBelt::A, true});
    CAPTURE(row.a_hz, row.b_hz);
    const auto c = compare_pluck_belts(row.a_hz, row.b_hz);
    CHECK(c.verdict == row.verdict);
    CHECK(c.tighten == row.tighten);
    CHECK(c.confirm_first == row.confirm_first);
    CHECK(c.gap_hz == Catch::Approx(row.b_hz - row.a_hz));
}
