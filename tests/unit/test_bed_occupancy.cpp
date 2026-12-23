// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bed_occupancy.h"

#include <string>

#include "../catch_amalgamated.hpp"

using ::PrintJobStatus;
using helix::BedOutlineSnapshot;

TEST_CASE("outline snapshot survives a round trip", "[bed_occupancy]") {
    BedOutlineSnapshot snap;
    snap.filename = "dir/part.gcode";
    snap.objects.push_back({{{10.0f, 20.0f}, {30.5f, 20.0f}, {30.5f, 40.25f}}});
    snap.objects.push_back(
        {{{100.0f, 100.0f}, {150.0f, 100.0f}, {150.0f, 150.0f}, {100.0f, 150.0f}}});

    const auto back =
        helix::bed_outline_snapshot_from_json(helix::bed_outline_snapshot_to_json(snap));
    REQUIRE(back.has_value());
    CHECK(back->filename == "dir/part.gcode");
    REQUIRE(back->objects.size() == 2);
    REQUIRE(back->objects[0].points.size() == 3);
    CHECK(back->objects[0].points[1].x == Catch::Approx(30.5f));
    CHECK(back->objects[0].points[2].y == Catch::Approx(40.3f));
    REQUIRE(back->objects[1].points.size() == 4);
    CHECK(back->objects[1].points[3].x == Catch::Approx(100.0f));
    CHECK(back->objects[1].points[3].y == Catch::Approx(150.0f));
}

TEST_CASE("outline snapshot caps objects and stores a long polygon as its bbox",
          "[bed_occupancy]") {
    BedOutlineSnapshot snap;
    snap.filename = "many.gcode";
    for (int o = 0; o < 70; ++o) {
        helix::BedObjectOutline outline;
        for (int p = 0; p < 40; ++p) {
            outline.points.emplace_back(static_cast<float>(o + p), static_cast<float>(2 * p));
        }
        snap.objects.push_back(outline);
    }
    snap.objects[1].points.resize(helix::kMaxSnapshotPointsPerObject);
    REQUIRE(snap.objects.size() > helix::kMaxSnapshotObjects);
    REQUIRE(snap.objects[0].points.size() > helix::kMaxSnapshotPointsPerObject);

    const auto back =
        helix::bed_outline_snapshot_from_json(helix::bed_outline_snapshot_to_json(snap));
    REQUIRE(back.has_value());
    CHECK(back->objects.size() == helix::kMaxSnapshotObjects);

    // Over the point cap: the whole object's bbox, corner by corner.
    const auto& box = back->objects[0].points;
    REQUIRE(box.size() == 4);
    CHECK(box[0].x == Catch::Approx(0.0f));
    CHECK(box[0].y == Catch::Approx(0.0f));
    CHECK(box[2].x == Catch::Approx(39.0f));
    CHECK(box[2].y == Catch::Approx(78.0f));

    // At the cap: the polygon itself.
    REQUIRE(back->objects[1].points.size() == helix::kMaxSnapshotPointsPerObject);
    CHECK(back->objects[1].points[31].x == Catch::Approx(32.0f));

    // The first objects are the ones kept.
    const auto& last = back->objects[helix::kMaxSnapshotObjects - 1].points;
    REQUIRE(last.size() == 4);
    CHECK(last[0].x == Catch::Approx(31.0f));
}

TEST_CASE("a malformed outline snapshot parses to nothing", "[bed_occupancy]") {
    for (const char* text : {"garbage", "", "{}", R"({"filename":"a","objects":{"x":1}})",
                             R"({"filename":"a","objects":[[["x",1]]]})"}) {
        CAPTURE(text);
        CHECK_FALSE(helix::bed_outline_snapshot_from_json(text).has_value());
    }
    CHECK(helix::bed_outline_snapshot_from_json(R"({"filename":"a","objects":[]})").has_value());
}
