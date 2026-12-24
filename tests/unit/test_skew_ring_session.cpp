// SPDX-License-Identifier: GPL-3.0-or-later

// The guided measuring of the skew ring, driven by readings as a user types them.

#include "skew_ring_session.h"

#include <cmath>
#include <limits>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::skew_ring;
using Catch::Approx;
using nlohmann::json;

namespace {

/// Enter @p mm twice, which fills a spot.
void twice(Session& s, double mm) {
    REQUIRE(s.enter(mm) == ReadingCheck::Ok);
    REQUIRE(s.enter(mm) == ReadingCheck::Ok);
}

/// All eight spots, outsides first.
void fill(Session& s, const std::array<double, 8>& mm) {
    for (const double v : mm) {
        twice(s, v);
    }
}

constexpr std::array<double, 8> kSquare = {112.0, 112.0, 112.0, 112.0, 88.0, 88.0, 88.0, 88.0};
/// The second direction read long on both sides, more on one: its walls are like the others',
/// the pairs differ by 0.1%, and it is the longer side that disagrees among itself more.
constexpr std::array<double, 8> kBadOutside = {112.0, 112.22, 112.0, 112.0,
                                               88.0,  88.18,  88.0,  88.0};
constexpr std::array<double, 8> kBadInside = {112.0, 112.18, 112.0, 112.0, 88.0, 88.22, 88.0, 88.0};
/// The K2 Plus ring of 2026-12-23, with a slip on the inside at one dot.
constexpr std::array<double, 8> kSlipInside = {112.04, 112.11, 112.04, 112.08,
                                               87.78,  87.94,  88.0,   87.98};

} // namespace

TEST_CASE("Skew session: the four outsides, then the four insides, two readings each",
          "[calibration][skew_ring]") {
    Session s(112);
    CHECK(s.count() == 8);
    for (size_t i = 0; i < 8; ++i) {
        CAPTURE(i);
        const bool outside = i < 4;
        CHECK(s.index() == i);
        CHECK(s.direction() == static_cast<Direction>(i % 4));
        CHECK(s.side() == (outside ? Side::Outside : Side::Inside));
        CHECK_FALSE(s.result());
        const double mm = outside ? 111.9 : 87.9;
        REQUIRE(s.enter(mm) == ReadingCheck::Ok);
        CHECK(s.wanted() == 1);
        REQUIRE(s.enter(mm) == ReadingCheck::Ok);
    }
    CHECK(s.done());
    CHECK_FALSE(s.uneven());
    const auto r = s.result();
    REQUIRE(r);
    // Every length 0.1 mm short of nominal, so the two of a direction sum to 199.8.
    CHECK(r->scale() == Approx(0.999));
    CHECK(r->skew == Approx(0.0).margin(1e-12));
}

TEST_CASE("Skew session: two readings apart ask for a third, and three are enough",
          "[calibration][skew_ring]") {
    Session s(112);
    REQUIRE(s.enter(112.0) == ReadingCheck::Ok);
    REQUIRE(s.enter(112.2) == ReadingCheck::Ok);
    CHECK(s.index() == 0);
    CHECK(s.wanted() == 1);
    CHECK(s.another() == Another::Spread);
    const double third = GENERATE(112.01, 112.5);
    REQUIRE(s.enter(third) == ReadingCheck::Ok);
    CHECK(s.index() == 1);
    REQUIRE(s.back());
    CHECK(s.readings().size() == 3);
    CHECK(s.wanted() == 0);
    CHECK(s.another() == Another::None);
}

TEST_CASE("Skew session: a contradiction asks once for the four spots of one side",
          "[calibration][skew_ring]") {
    const bool outside = GENERATE(true, false);
    CAPTURE(outside);
    Session s(112);
    fill(s, outside ? kBadOutside : kBadInside);

    CHECK_FALSE(s.done());
    CHECK_FALSE(s.result());
    const size_t first = outside ? 0 : 4;
    const double good = outside ? 112.0 : 88.0;
    const double bad = good + 0.22;
    for (size_t i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(s.index() == first + i);
        CHECK(s.readings().empty());
        CHECK(s.another() == Another::Contradiction);
        CHECK(s.earlier_readings() == std::vector<double>(2, i == 1 ? bad : good));
        twice(s, good);
    }
    CHECK(s.done());
    REQUIRE(s.result());
    // The other side is still 0.18 mm long in one direction, over 200: odd walls there.
    CHECK(s.uneven());
    CHECK(s.result()->skew == Approx(0.0009).margin(1e-6));
    // The side that was not asked for keeps its readings.
    REQUIRE(s.go_to(outside ? 4 : 0));
    CHECK(s.readings().size() == 2);
}

TEST_CASE("Skew session: one direction with odd walls is asked for again, once",
          "[calibration][skew_ring]") {
    Session s(112);
    fill(s, kSlipInside);
    CHECK_FALSE(s.done());
    CHECK(s.index() == 0);
    CHECK(s.another() == Another::Walls);
    CHECK(s.earlier_readings() == std::vector<double>{112.04, 112.04});
    twice(s, 112.04);
    CHECK(s.index() == 4);
    CHECK(s.another() == Another::Walls);
    CHECK(s.earlier_readings() == std::vector<double>{87.78, 87.78});
    // The same again is the ring, not a slip.
    twice(s, GENERATE(87.92, 87.78));
    CHECK(s.done());
    CHECK_FALSE(s.uneven());

    // On a diagonal the same oddity reads as skew, so that skew is not to be trusted.
    Session diagonal(112);
    fill(diagonal, {112.0, 112.2, 112.0, 112.0, 88.0, 88.0, 88.0, 88.0});
    twice(diagonal, 112.2);
    twice(diagonal, 88.0);
    REQUIRE(diagonal.done());
    CHECK(consistent(*diagonal.result()));
    CHECK(diagonal.uneven());
}

TEST_CASE("Skew session: a restart loses nothing", "[calibration][skew_ring]") {
    Session s(112);
    fill(s, kBadOutside);
    twice(s, 112.0);
    REQUIRE(s.enter(111.98) == ReadingCheck::Ok);
    REQUIRE(s.go_to(0));

    const auto restored = Session::from_json(json::parse(s.to_json().dump(), nullptr, false));
    REQUIRE(restored);
    Session r = *restored;
    CHECK(r.ring_mm() == 112);
    CHECK(r.index() == 0);
    CHECK(r.readings() == std::vector<double>{112.0, 112.0});
    CHECK(r.earlier_readings() == std::vector<double>{112.0, 112.0});
    CHECK(r.reached() == 7);
    REQUIRE(r.go_to(1));
    CHECK(r.readings() == std::vector<double>{111.98});
    CHECK(r.earlier_readings() == std::vector<double>{112.22, 112.22});
    CHECK(r.another() == Another::Contradiction);
    REQUIRE(r.enter(111.98) == ReadingCheck::Ok);
    twice(r, 112.6);
    twice(r, 112.0);
    // Asked once already: a second contradiction is not asked about again.
    CHECK(r.done());
    CHECK(r.uneven());
}

TEST_CASE("Skew session: saved state that is not this format is refused",
          "[calibration][skew_ring]") {
    Session s(112);
    fill(s, kBadOutside);
    const json good = s.to_json();
    REQUIRE(Session::from_json(good));

    const auto spoiled = [&good](const char* path, const json& value) {
        json j = good;
        j[json::json_pointer(path)] = value;
        INFO(path << " = " << value.dump());
        CHECK_FALSE(Session::from_json(j));
    };
    spoiled("/version", 2);
    spoiled("/ring_mm", 100);
    spoiled("/index", 8);
    spoiled("/reached", 8);
    spoiled("/spots", json::array());
    spoiled("/spots/4", json::array({"88.0"}));
    spoiled("/spots/4", json::array({112.0}));
    spoiled("/spots/4", json::array({88.0, 88.0, 88.0, 88.0}));
    spoiled("/set_aside/0", json::array({88.0}));

    for (const char* key : {"version", "ring_mm", "index", "reached", "spots"}) {
        json j = good;
        j.erase(key);
        CAPTURE(key);
        CHECK_FALSE(Session::from_json(j));
    }
    CHECK_FALSE(Session::from_json(json()));
    CHECK_FALSE(Session::from_json(json::array()));
}
