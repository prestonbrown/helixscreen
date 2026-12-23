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
