// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_pluck_aggregator.cpp
 * @brief One belt's reading from a series of plucks
 */

#include "../../include/pluck_aggregator.h"

#include <initializer_list>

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

TEST_CASE("PluckAggregator gives no reading before three plucks agree",
          "[belt_tension][pluck_aggregate]") {
    CHECK(series({}).reading().verdict == SeriesVerdict::AGAIN);
    const auto two = series({79.0f, 79.2f}).reading();
    CHECK(two.verdict == SeriesVerdict::AGAIN);
    CHECK(two.frequency_hz == 0.0f);
    const auto three = series({79.0f, 79.2f, 79.4f}).reading();
    CHECK(three.verdict == SeriesVerdict::GOOD);
    CHECK(three.used == 3);
    CHECK(three.frequency_hz == Catch::Approx(79.2f));
}

TEST_CASE("PluckAggregator leaves out a clear reading far from the group most plucks agree in",
          "[belt_tension][pluck_aggregate]") {
    // A double knock reads as a clear 86.4 Hz among a belt's plucks at 79.
    const auto r = series({79.1f, 79.0f, 86.4f, 79.2f, 79.1f}).reading();
    REQUIRE(r.verdict == SeriesVerdict::GOOD);
    CHECK(r.drops[2] == SeriesDrop::APART);
    CHECK(r.used == 4);
    CHECK(r.frequency_hz == Catch::Approx(79.1f).margin(0.01f));
}

TEST_CASE("PluckAggregator leaves out one stray, and gives no reading for two",
          "[belt_tension][pluck_aggregate]") {
    // 1.5 Hz off: within kSpanShare of the group, beyond kSpreadHz of its median.
    const auto one = series({80.0f, 80.1f, 81.5f, 80.2f, 80.0f}).reading();
    REQUIRE(one.verdict == SeriesVerdict::GOOD);
    CHECK(one.drops[2] == SeriesDrop::STRAY);
    CHECK(one.frequency_hz == Catch::Approx(80.075f).margin(0.01f));
    CHECK(series({80.0f, 80.1f, 81.5f, 80.2f, 78.6f}).reading().verdict == SeriesVerdict::SPREAD);
}

TEST_CASE("PluckAggregator gives no reading for plucks in no majority group",
          "[belt_tension][pluck_aggregate]") {
    const auto r = series({70.0f, 75.0f, 80.0f, 85.0f}).reading();
    CHECK(r.verdict == SeriesVerdict::SPANS);
    CHECK(r.frequency_hz == 0.0f);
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

TEST_CASE("PluckAggregator averages the latest plucks that agree",
          "[belt_tension][pluck_aggregate]") {
    // A belt just tensioned settles: the earliest plucks count least.
    const auto r = series({80.0f, 80.1f, 80.2f, 80.3f, 80.4f, 80.5f, 80.6f}).reading();
    REQUIRE(r.verdict == SeriesVerdict::GOOD);
    CHECK(r.used == PluckAggregator::kUseLast);
    CHECK(r.drops[0] == SeriesDrop::EARLIER);
    CHECK(r.drops[1] == SeriesDrop::EARLIER);
    CHECK(r.drops[2] == SeriesDrop::NONE);
    CHECK(r.frequency_hz == Catch::Approx(80.4f).margin(0.01f));
}

TEST_CASE("PluckAggregator reads a belt that settled once its latest plucks agree",
          "[belt_tension][pluck_aggregate]") {
    // A belt just tensioned rings low for its first plucks, then settles: the early
    // pair is no reason to refuse the reading the latest five agree on.
    const auto r = series({78.0f, 78.5f, 80.0f, 80.1f, 80.2f, 80.1f, 80.0f}).reading();
    REQUIRE(r.verdict == SeriesVerdict::GOOD);
    CHECK(r.drops[0] == SeriesDrop::EARLIER);
    CHECK(r.frequency_hz == Catch::Approx(80.08f).margin(0.01f));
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
