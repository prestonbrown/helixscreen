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
    const Direction directions[] = {Direction::LeftRight, Direction::RightBack,
                                    Direction::FrontBack, Direction::LeftBack};
    for (size_t i = 0; i < 8; ++i) {
        CAPTURE(i);
        const bool outside = i < 4;
        CHECK(s.index() == i);
        CHECK(s.direction() == directions[i % 4]);
        CHECK(s.side() == (outside ? Side::Outside : Side::Inside));
        CHECK(s.nominal() == (outside ? 112.0 : 88.0));
        CHECK(s.readings().empty());
        CHECK(s.wanted() == 2);
        CHECK(s.another() == Another::None);
        CHECK_FALSE(s.done());
        CHECK_FALSE(s.result());
        const double mm = outside ? 111.9 : 87.9;
        REQUIRE(s.enter(mm) == ReadingCheck::Ok);
        CHECK(s.index() == i);
        CHECK(s.readings() == std::vector<double>{mm});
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

TEST_CASE("Skew session: the smaller ring has its own lengths", "[calibration][skew_ring]") {
    Session s(92);
    CHECK(s.ring_mm() == 92);
    CHECK(s.nominal() == 92.0);
    CHECK(s.enter(112.0) == ReadingCheck::OtherRing);
    CHECK(s.enter(92.0) == ReadingCheck::Ok);
}

TEST_CASE("Skew session: a refused reading is not kept", "[calibration][skew_ring]") {
    Session s(112);
    CHECK(s.enter(88.0) == ReadingCheck::OtherJaws);
    CHECK(s.readings().empty());
    CHECK(s.enter(4.41) == ReadingCheck::Inches);
    CHECK(s.readings().empty());
    CHECK(s.enter(std::numeric_limits<double>::quiet_NaN()) == ReadingCheck::Implausible);
    CHECK(s.readings().empty());
    CHECK(s.index() == 0);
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

TEST_CASE("Skew session: going back and forward over the spots already reached",
          "[calibration][skew_ring]") {
    Session s(112);
    CHECK_FALSE(s.back());
    CHECK_FALSE(s.forward());
    CHECK_FALSE(s.go_to(1));
    twice(s, 112.0);
    twice(s, 112.1);
    CHECK(s.index() == 2);
    REQUIRE(s.back());
    REQUIRE(s.back());
    CHECK(s.index() == 0);
    CHECK(s.readings() == std::vector<double>{112.0, 112.0});
    REQUIRE(s.forward());
    CHECK(s.index() == 1);
    REQUIRE(s.go_to(2));
    CHECK_FALSE(s.forward());
    CHECK_FALSE(s.go_to(3));
    CHECK_FALSE(s.go_to(8));
    CHECK(s.index() == 2);
}

TEST_CASE("Skew session: a spot measured again", "[calibration][skew_ring]") {
    Session s(112);
    twice(s, 112.0);
    twice(s, 112.0);
    twice(s, 112.0);
    REQUIRE(s.go_to(1));

    SECTION("typing into a full spot starts it over") {
        REQUIRE(s.enter(112.1) == ReadingCheck::Ok);
        CHECK(s.index() == 1);
        CHECK(s.readings() == std::vector<double>{112.1});
        CHECK(s.wanted() == 1);
    }
    SECTION("a refused reading leaves a full spot as it was") {
        CHECK(s.enter(88.0) == ReadingCheck::OtherJaws);
        CHECK(s.readings().size() == 2);
    }
    SECTION("cleared, it wants two again, and filling it goes on where the set is short") {
        s.clear();
        CHECK(s.readings().empty());
        CHECK(s.wanted() == 2);
        twice(s, 112.0);
        CHECK(s.index() == 3);
    }
}

TEST_CASE("Skew session: a changed spot takes the result with it", "[calibration][skew_ring]") {
    Session s(112);
    fill(s, kSquare);
    REQUIRE(s.done());
    REQUIRE(s.go_to(1));
    s.clear();
    CHECK_FALSE(s.done());
    CHECK_FALSE(s.result());
    twice(s, 112.1);
    REQUIRE(s.done());
    // The second direction's scale is 200.1 / 200.
    CHECK(s.result()->skew == Approx(0.0005).margin(1e-6));
}

TEST_CASE("Skew session: a contradiction asks once for the four spots of one side",
          "[calibration][skew_ring]") {
    const bool outside = GENERATE(true, false);
    CAPTURE(outside);
    Session s(112);
    fill(s, outside ? kBadOutside : kBadInside);

    CHECK_FALSE(s.done());
    CHECK_FALSE(s.result());
    CHECK_FALSE(s.uneven());
    const size_t first = outside ? 0 : 4;
    const double good = outside ? 112.0 : 88.0;
    const double bad = good + 0.22;
    for (size_t i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(s.index() == first + i);
        CHECK(s.readings().empty());
        CHECK(s.wanted() == 2);
        CHECK(s.another() == Another::Contradiction);
        CHECK(s.earlier_readings() == std::vector<double>(2, i == 1 ? bad : good));
        twice(s, good);
    }
    CHECK(s.done());
    CHECK_FALSE(s.uneven());
    REQUIRE(s.result());
    // The other side is still 0.18 mm long in one direction, over 200.
    CHECK(s.result()->skew == Approx(0.0009).margin(1e-6));
    // The side that was not asked for keeps its readings.
    REQUIRE(s.go_to(outside ? 4 : 0));
    CHECK(s.readings().size() == 2);
    CHECK(s.earlier_readings().empty());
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

    // Read right the first time, the same ring asks for nothing.
    Session clean(112);
    auto mm = kSlipInside;
    mm[4] = 87.92;
    fill(clean, mm);
    CHECK(clean.done());
}

TEST_CASE("Skew session: still contradicting, the print is uneven and nothing more is asked",
          "[calibration][skew_ring]") {
    Session s(112);
    fill(s, kBadOutside);
    twice(s, 112.0);
    twice(s, 112.22);
    twice(s, 112.0);
    twice(s, 112.0);
    REQUIRE(s.done());
    CHECK(s.uneven());
    REQUIRE(s.result());
    CHECK_FALSE(skew_established(*s.result()));

    REQUIRE(s.go_to(1));
    twice(s, 112.5);
    CHECK(s.done());
    CHECK(s.uneven());
}

TEST_CASE("Skew session: a spot asked for again that spreads says so", "[calibration][skew_ring]") {
    Session s(112);
    fill(s, kBadOutside);
    REQUIRE(s.enter(112.0) == ReadingCheck::Ok);
    REQUIRE(s.enter(112.3) == ReadingCheck::Ok);
    CHECK(s.another() == Another::Spread);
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

TEST_CASE("Skew session: the spots not yet reached stay out of reach after a restart",
          "[calibration][skew_ring]") {
    Session s(92);
    twice(s, 92.0);
    auto r = Session::from_json(s.to_json());
    REQUIRE(r);
    CHECK(r->ring_mm() == 92);
    CHECK(r->index() == 1);
    CHECK_FALSE(r->go_to(2));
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
    // With no readings to give it away, the ring size itself has to be a shipped one.
    json empty = Session(112).to_json();
    REQUIRE(Session::from_json(empty));
    empty["ring_mm"] = 100;
    CHECK_FALSE(Session::from_json(empty));

    spoiled("/version", 2);
    spoiled("/version", "1");
    spoiled("/ring_mm", 100);
    spoiled("/ring_mm", nullptr);
    spoiled("/index", -1);
    spoiled("/index", 8);
    spoiled("/reached", 8);
    spoiled("/reached", 1.5);
    spoiled("/spots", json::object());
    spoiled("/spots", json::array());
    spoiled("/spots/0", 112.0);
    spoiled("/spots/4", json::array({"88.0"}));
    spoiled("/spots/4", json::array({112.0}));
    spoiled("/spots/4", json::array({88.0, 88.0, 88.0, 88.0}));
    spoiled("/set_aside", 1);
    spoiled("/set_aside", json::array());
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
