// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_pluck_aggregator.cpp
 * @brief One belt's reading from a series of plucks
 */

#include "../../include/pluck_aggregator.h"

#include <initializer_list>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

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

TEST_CASE("PluckAggregator reset forgets the plucks and ignores non-positive ones",
          "[belt_tension][pluck_aggregate]") {
    auto agg = series({80.0f, 80.1f, 80.2f, 0.0f, -5.0f});
    CHECK(agg.count() == 3);
    agg.reset();
    CHECK(agg.count() == 0);
    CHECK(agg.reading().verdict == SeriesVerdict::AGAIN);
    CHECK(agg.median() == 0.0f);
}
