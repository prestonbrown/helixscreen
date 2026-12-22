// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bed_grid.h"

#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using helix::bed_grid_lines;
using helix::BedGridSegment;
using helix::BedPoint;
using helix::clip_to_round_bed;
using helix::RoundBed;
using helix::segment_in_round_bed;

namespace {

std::vector<double> vertical_xs(const std::vector<BedGridSegment>& lines) {
    std::vector<double> xs;
    for (const auto& s : lines) {
        if (s.x1 == s.x2) {
            xs.push_back(s.x1);
        }
    }
    return xs;
}

std::vector<double> horizontal_ys(const std::vector<BedGridSegment>& lines) {
    std::vector<double> ys;
    for (const auto& s : lines) {
        if (s.y1 == s.y2) {
            ys.push_back(s.y1);
        }
    }
    return ys;
}

} // namespace

TEST_CASE("rectangular bed grid: interior multiples, edge to edge", "[bed_grid]") {
    const auto lines = bed_grid_lines(0, 235, 0, 220, 50, false);

    // 0 is the perimeter; 250 is past the bed.
    CHECK(vertical_xs(lines) == std::vector<double>{50, 100, 150, 200});
    CHECK(horizontal_ys(lines) == std::vector<double>{50, 100, 150, 200});
    REQUIRE(lines.size() == 8);
    for (const auto& s : lines) {
        if (s.x1 == s.x2) {
            CHECK(s.y1 == 0.0);
            CHECK(s.y2 == 220.0);
        } else {
            CHECK(s.x1 == 0.0);
            CHECK(s.x2 == 235.0);
        }
    }
}

TEST_CASE("round bed grid: chords of the circle inscribed in the box", "[bed_grid]") {
    struct Row {
        const char* name;
        double x0, x1, y0, y1;
        std::vector<double> xs, ys;
        double cx, cy, r;
    };
    const Row rows[] = {
        {"centered delta",
         -125,
         125,
         -125,
         125,
         {-100, -50, 0, 50, 100},
         {-100, -50, 0, 50, 100},
         0,
         0,
         125},
        {"0-based box", 0, 250, 0, 250, {50, 100, 150, 200}, {50, 100, 150, 200}, 125, 125, 125},
        // Radius is the smaller half-size: x = +-150 lies outside the circle.
        {"non-square box", -200, 200, -100, 100, {-50, 0, 50}, {-50, 0, 50}, 0, 0, 100},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto lines = bed_grid_lines(row.x0, row.x1, row.y0, row.y1, 50, true);
        CHECK(vertical_xs(lines) == row.xs);
        CHECK(horizontal_ys(lines) == row.ys);
        for (const auto& s : lines) {
            CAPTURE(s.x1, s.y1, s.x2, s.y2);
            CHECK(std::hypot(s.x1 - row.cx, s.y1 - row.cy) == Approx(row.r));
            CHECK(std::hypot(s.x2 - row.cx, s.y2 - row.cy) == Approx(row.r));
        }
    }
}

TEST_CASE("bed grid is empty for a degenerate box or spacing", "[bed_grid]") {
    CHECK(bed_grid_lines(0, 0, 0, 200, 50, false).empty());
    CHECK(bed_grid_lines(100, 0, 0, 200, 50, true).empty());
    CHECK(bed_grid_lines(0, 200, 0, 200, 0, false).empty());
    CHECK(bed_grid_lines(0, 200, 0, 200, -50, true).empty());
    // A bed smaller than one spacing has no interior line.
    CHECK(bed_grid_lines(10, 40, 10, 40, 50, false).empty());
}

TEST_CASE("inscribed round bed is centred, radius the smaller half-size", "[bed_grid]") {
    const auto bed = helix::inscribed_round_bed(0, 300, -50, 150);
    CHECK(bed.cx == 150.0);
    CHECK(bed.cy == 50.0);
    CHECK(bed.r == 100.0);
}

TEST_CASE("clip to round bed keeps what is inside and drops what is outside", "[bed_grid]") {
    struct Row {
        const char* name;
        RoundBed bed;
        std::vector<BedPoint> cell;
        bool inside;
    };
    const Row rows[] = {
        {"inside", {0, 0, 100}, {{-10, -10}, {10, -10}, {10, 10}, {-10, 10}}, true},
        {"box corner", {0, 0, 100}, {{80, 80}, {100, 80}, {100, 100}, {80, 100}}, false},
        {"off-origin inside",
         {125, 125, 125},
         {{100, 100}, {150, 100}, {150, 150}, {100, 150}},
         true},
        {"off-origin corner", {125, 125, 125}, {{0, 0}, {20, 0}, {20, 20}, {0, 20}}, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto out = clip_to_round_bed(row.cell, row.bed);
        REQUIRE(out.size() == (row.inside ? row.cell.size() : 0));
        for (size_t i = 0; i < out.size(); i++) {
            CHECK(out[i].x == row.cell[i].x);
            CHECK(out[i].y == row.cell[i].y);
        }
    }
}

TEST_CASE("clip to round bed trims a straddling cell to the circle", "[bed_grid]") {
    const RoundBed bed{0, 0, 100};
    const std::vector<BedPoint> cell{{50, 50}, {100, 50}, {100, 100}, {50, 100}};
    const auto out = clip_to_round_bed(cell, bed);
    REQUIRE(out.size() >= 3);
    bool touches_circle = false;
    for (const auto& p : out) {
        const double d = std::hypot(p.x, p.y);
        CHECK(d <= 100.0 + 1e-9);
        if (d > 99.0) {
            touches_circle = true;
        }
        // Still inside the cell.
        CHECK(p.x >= 50.0 - 1e-9);
        CHECK(p.y >= 50.0 - 1e-9);
    }
    CHECK(touches_circle);
    // The inner corner survives.
    bool has_inner_corner = false;
    for (const auto& p : out) {
        has_inner_corner |= p.x == Approx(50.0) && p.y == Approx(50.0);
    }
    CHECK(has_inner_corner);
}

TEST_CASE("segment in round bed", "[bed_grid]") {
    const RoundBed bed{0, 0, 100};

    SECTION("wholly inside is the full range") {
        auto t = segment_in_round_bed({-50, 0}, {50, 0}, bed);
        REQUIRE(t);
        CHECK(t->first == 0.0);
        CHECK(t->second == 1.0);
    }
    SECTION("crossing the circle is cut where it meets it") {
        // From the centre out to x=200: inside up to x=100, half way.
        auto t = segment_in_round_bed({0, 0}, {200, 0}, bed);
        REQUIRE(t);
        CHECK(t->first == 0.0);
        CHECK(t->second == Approx(0.5));
    }
    SECTION("a chord through both sides") {
        auto t = segment_in_round_bed({-200, 60}, {200, 60}, bed);
        REQUIRE(t);
        // x = +-80 on y = 60.
        CHECK(t->first == Approx(120.0 / 400.0));
        CHECK(t->second == Approx(280.0 / 400.0));
    }
    SECTION("wholly outside is nothing") {
        CHECK_FALSE(segment_in_round_bed({90, 90}, {100, 100}, bed));
        CHECK_FALSE(segment_in_round_bed({-200, 150}, {200, 150}, bed));
    }
}

TEST_CASE("bed outline: four edges, or a polygon on the inscribed circle", "[bed_grid]") {
    CHECK(helix::bed_outline_segments(0, 300, -20, 200, false).size() == 4);

    const auto round = helix::bed_outline_segments(-125, 125, -125, 125, true);
    REQUIRE(round.size() == static_cast<size_t>(helix::kRoundBedSegments));
    for (size_t i = 0; i < round.size(); i++) {
        CHECK(std::hypot(round[i].x1, round[i].y1) == Approx(125.0));
        // Closed: each segment starts where the previous ended.
        const auto& prev = round[(i + round.size() - 1) % round.size()];
        CHECK(round[i].x1 == Approx(prev.x2).margin(1e-9));
        CHECK(round[i].y1 == Approx(prev.y2).margin(1e-9));
    }

    CHECK(helix::bed_outline_segments(0, 0, 0, 100, true).empty());
}
