// SPDX-License-Identifier: GPL-3.0-or-later

// The skew ring's arithmetic, fed rings distorted by known amounts.

#include "skew_ring.h"

#include <cmath>

#include "../catch_amalgamated.hpp"

using namespace helix::skew_ring;
using Catch::Approx;

namespace {

struct Distortion {
    double skew = 0.0; ///< X shift per mm of Y
    double scale_x = 1.0;
    double scale_y = 1.0;
    double wall_offset_mm = 0.0;
    double diagonal_bias = 0.0; ///< a caliper that reads diagonal 2 long and 4 short
};

/// What a perfect caliper reads on a ring printed with @p d. The bed maps (x, y) to
/// (sx * (x + skew * y), sy * y); a flat with normal n stays flat, and the distance
/// between two of them is the nominal one over the length of n through the inverse map.
Readings printed(int ring_mm, const Distortion& d, bool turned = false) {
    Readings r;
    r.ring_mm = ring_mm;
    for (size_t i = 0; i < kDirections; ++i) {
        const double angle = (45.0 * static_cast<double>(i) + (turned ? 90.0 : 0.0)) * M_PI / 180.0;
        const double nx = std::cos(angle) / d.scale_x;
        const double ny = (std::sin(angle) - d.skew * std::cos(angle)) / d.scale_y;
        double stretch = 1.0 / std::hypot(nx, ny);
        if (i == 1) {
            stretch *= 1.0 + d.diagonal_bias / 2.0;
        } else if (i == 3) {
            stretch *= 1.0 - d.diagonal_bias / 2.0;
        }
        const auto dir = static_cast<Direction>(i);
        r.at(dir, Side::Outside).readings_mm = {ring_mm * stretch + d.wall_offset_mm};
        r.at(dir, Side::Inside).readings_mm = {(ring_mm - 24) * stretch - d.wall_offset_mm};
    }
    return r;
}

helix::tuning::PrintArea bed(float x, float y) {
    return {0.0f, x, 0.0f, y};
}

} // namespace

TEST_CASE("Skew ring: each error comes out of the readings on its own",
          "[calibration][skew_ring]") {
    const int ring = GENERATE(112, 92);
    CAPTURE(ring);

    SECTION("all three at once") {
        const auto r = solve(printed(ring, {0.0021, 0.9965, 0.9965, 0.07}));
        REQUIRE(r);
        CHECK(r->skew == Approx(0.0021).margin(1e-5));
        CHECK(r->scale() == Approx(0.9965).margin(1e-5));
        CHECK(r->wall_offset_mm == Approx(0.07).margin(1e-3));
    }
    SECTION("a skew the other way is negative") {
        const auto r = solve(printed(ring, {-0.003}));
        REQUIRE(r);
        CHECK(r->skew == Approx(-0.003).margin(1e-5));
    }
    SECTION("over-extrusion is neither skew nor shrinkage") {
        const auto r = solve(printed(ring, {0.0, 1.0, 1.0, 0.15}));
        REQUIRE(r);
        CHECK(r->skew == Approx(0.0).margin(1e-9));
        CHECK(r->scale() == Approx(1.0).margin(1e-9));
        CHECK(r->wall_offset_mm == Approx(0.15));
    }
    SECTION("axes that disagree keep their own scales") {
        const auto r = solve(printed(ring, {0.0, 0.998, 0.994}));
        REQUIRE(r);
        CHECK(r->scale_x == Approx(0.998));
        CHECK(r->scale_y == Approx(0.994));
        CHECK(r->skew == Approx(0.0).margin(1e-9));
    }
}

TEST_CASE("Skew ring: a turned ring tells the printer's skew from the caliper's",
          "[calibration][skew_ring]") {
    const Distortion d{0.002, 0.997, 0.997, 0.05, 0.0006};
    const auto normal = solve(printed(112, d));
    const auto turned = solve(printed(112, d, true));
    REQUIRE(normal);
    REQUIRE(turned);
    const TurnedCheck check = compare_turned(*normal, *turned);
    CHECK(check.printer_skew == Approx(0.002).margin(1e-5));
    CHECK(check.other == Approx(0.0006).margin(1e-5));
}

TEST_CASE("Skew ring: one slipped reading of three changes nothing", "[calibration][skew_ring]") {
    Readings r = printed(112, {0.002});
    Spot& spot = r.at(Direction::RightBack, Side::Outside);
    const double good = spot.readings_mm[0];
    spot.readings_mm = {good + 0.4, good, good - 0.01};
    const auto result = solve(r);
    REQUIRE(result);
    CHECK(result->skew == Approx(0.002).margin(1e-5));
    CHECK(worth_repeating(spot));
    CHECK_FALSE(worth_repeating(Spot{{good, good + 0.03}}));
}

TEST_CASE("Skew ring: a missing or impossible reading gives no result",
          "[calibration][skew_ring]") {
    Readings r = printed(112, {});
    REQUIRE(solve(r));
    SECTION("missing") {
        r.at(Direction::FrontBack, Side::Inside).readings_mm.clear();
        CHECK_FALSE(solve(r));
    }
    SECTION("the inside length typed as the outside one") {
        r.at(Direction::LeftBack, Side::Outside).readings_mm = {88.0};
        CHECK_FALSE(solve(r));
    }
    SECTION("measured on the other ring") {
        r.ring_mm = 92;
        CHECK_FALSE(solve(r));
    }
}

TEST_CASE("Skew ring: the largest ring that fits the bed with its tabs",
          "[calibration][skew_ring]") {
    CHECK(pick_ring(bed(350, 350)) == 112);
    CHECK(pick_ring(bed(124, 124)) == 112);
    CHECK(pick_ring(bed(120, 120)) == 92);
    CHECK(pick_ring(bed(235, 110)) == 92);
    CHECK_FALSE(pick_ring(bed(100, 100)));
}

TEST_CASE("Skew ring: readings that contradict each other are caught", "[calibration][skew_ring]") {
    // Nothing a printer does to the ring counts as a contradiction.
    const auto distorted = solve(printed(112, {0.004, 0.998, 0.993, 0.12}));
    REQUIRE(distorted);
    CHECK(consistent(*distorted));

    SECTION("a slip on one spot") {
        const auto d = GENERATE(Direction::LeftRight, Direction::RightBack, Direction::FrontBack,
                                Direction::LeftBack);
        const double slip = GENERATE(0.3, -0.3);
        Readings r = printed(112, {0.001});
        const Side side = GENERATE(Side::Outside, Side::Inside);
        r.at(d, side).readings_mm[0] += slip;
        const auto result = solve(r);
        REQUIRE(result);
        CHECK_FALSE(consistent(*result));
        CHECK(result->doubtful == side);
    }
    SECTION("a set taken by hand, one reading a spot") {
        Readings r;
        const double measured[4][2] = {
            {111.71, 87.88}, {111.93, 88.03}, {111.73, 88.02}, {111.83, 87.89}};
        for (size_t i = 0; i < kDirections; ++i) {
            r.at(static_cast<Direction>(i), Side::Outside).readings_mm = {measured[i][0]};
            r.at(static_cast<Direction>(i), Side::Inside).readings_mm = {measured[i][1]};
        }
        const auto result = solve(r);
        REQUIRE(result);
        // Its diagonals differ by 0.24 mm over 200, and its two pairs by 0.17.
        CHECK(result->skew == Approx(0.0012).margin(1e-5));
        CHECK_FALSE(consistent(*result));
        CHECK(result->doubtful == Side::Outside);
    }
}

TEST_CASE("Skew ring: a refused reading says what went wrong", "[calibration][skew_ring]") {
    struct Case {
        int ring;
        Side side;
        double reading;
        ReadingCheck expected;
    };
    const auto c = GENERATE(Case{112, Side::Outside, 111.71, ReadingCheck::Ok},
                            Case{112, Side::Inside, 87.88, ReadingCheck::Ok},
                            Case{112, Side::Outside, 4.398, ReadingCheck::Inches},
                            Case{112, Side::Inside, 3.460, ReadingCheck::Inches},
                            Case{112, Side::Outside, 87.88, ReadingCheck::OtherJaws},
                            Case{112, Side::Inside, 111.71, ReadingCheck::OtherJaws},
                            Case{112, Side::Outside, 91.8, ReadingCheck::OtherRing},
                            Case{92, Side::Inside, 87.88, ReadingCheck::OtherRing},
                            Case{112, Side::Outside, 117.1, ReadingCheck::Implausible},
                            Case{112, Side::Outside, 0.0, ReadingCheck::Implausible});
    CAPTURE(c.ring, c.reading);
    CHECK(check_reading(c.ring, c.side, c.reading) == c.expected);
}
