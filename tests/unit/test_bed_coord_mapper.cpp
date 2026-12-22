// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/bed_coord_mapper.h"

#include "../catch_amalgamated.hpp"

using helix::BedCoordMapper;

TEST_CASE("BedCoordMapper flips Y so bed origin is bottom-left", "[bed_coord_mapper]") {
    // Square bed, square viewport, scale 1.0, no centering slack on X.
    BedCoordMapper m(100.0f, 100.0f, 100, 100);

    auto [x0, y0] = m.mm_to_px(0.0f, 0.0f);
    auto [x1, y1] = m.mm_to_px(0.0f, 100.0f);

    // y=0mm is the BOTTOM of the plate, so it maps to the LARGER pixel y.
    REQUIRE(y0 > y1);
    REQUIRE(y0 == Catch::Approx(100.0f));
    REQUIRE(y1 == Catch::Approx(0.0f));
    REQUIRE(x0 == Catch::Approx(x1));
}

TEST_CASE("BedCoordMapper honours a center origin for delta beds", "[bed_coord_mapper]") {
    // A 200mm delta bed spans -100..+100. Its center (0,0) must land in the
    // middle of the viewport, not at a corner.
    BedCoordMapper m(200.0f, 200.0f, 200, 200, -100.0f, -100.0f);

    auto [cx, cy] = m.mm_to_px(0.0f, 0.0f);
    REQUIRE(cx == Catch::Approx(100.0f));
    REQUIRE(cy == Catch::Approx(100.0f));
}

TEST_CASE("BedCoordMapper px_to_mm inverts mm_to_px", "[bed_coord_mapper]") {
    struct Row {
        const char* name;
        BedCoordMapper mapper;
        float pts[4][2];
    };
    // The wide viewport is letterboxed in X; the delta bed has a center origin.
    const Row rows[] = {
        {"wide viewport", {100.0f, 100.0f, 400, 200}, {{0, 0}, {100, 100}, {12.5, 87.5}, {0, 100}}},
        {"delta",
         {200.0f, 200.0f, 200, 200, -100.0f, -100.0f},
         {{-100, -100}, {100, 100}, {0, 0}, {-42.5, 17.5}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        for (const auto& p : row.pts) {
            CAPTURE(p[0], p[1]);
            auto [px, py] = row.mapper.mm_to_px(p[0], p[1]);
            auto [x, y] = row.mapper.px_to_mm(px, py);
            CHECK(x == Catch::Approx(p[0]).margin(1e-3f));
            CHECK(y == Catch::Approx(p[1]).margin(1e-3f));
        }
    }
}

TEST_CASE("BedCoordMapper px_to_mm maps a letterbox-margin point outside the bed",
          "[bed_coord_mapper]") {
    // A 100mm bed in 400x200px: x slack is 100px per
    // side, so px x=50 sits in the left margin and must invert to a negative
    // mm x. The mapper is deliberately unclamped; callers clamp.
    BedCoordMapper m(100.0f, 100.0f, 400, 200);
    auto [x, y] = m.px_to_mm(50.0f, 100.0f);
    REQUIRE(x < 0.0f);
    REQUIRE(y >= 0.0f);
    REQUIRE(y <= 100.0f);
}
