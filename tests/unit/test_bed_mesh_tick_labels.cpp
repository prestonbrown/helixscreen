// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_bed_mesh_tick_labels.cpp
 * @brief select_non_overlapping_boxes(): which axis numbers of the 3D bed mesh view get drawn.
 *
 * Run with: ./build/bin/helix-tests "[bed_mesh][tick_labels]"
 */

#include "bed_mesh_overlays.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::mesh::select_non_overlapping_boxes;

namespace {

lv_area_t make_box(int x1, int y1, int x2, int y2) {
    lv_area_t a;
    a.x1 = x1;
    a.y1 = y1;
    a.x2 = x2;
    a.y2 = y2;
    return a;
}

std::vector<bool> kept_flags(const std::vector<lv_area_t>& boxes) {
    bool keep[16] = {};
    REQUIRE(boxes.size() <= 16);
    select_non_overlapping_boxes(boxes.data(), boxes.size(), keep);
    return std::vector<bool>(keep, keep + boxes.size());
}

} // namespace

TEST_CASE("tick labels: separate boxes are all drawn", "[bed_mesh][tick_labels]") {
    CHECK(kept_flags({make_box(0, 0, 10, 10), make_box(20, 0, 30, 10), make_box(0, 20, 10, 30)}) ==
          std::vector<bool>{true, true, true});
}

TEST_CASE("tick labels: a later box overlapping an earlier one is left out",
          "[bed_mesh][tick_labels]") {
    // The first box has priority; the second reaches into it.
    CHECK(kept_flags({make_box(0, 0, 10, 10), make_box(8, 4, 20, 14)}) ==
          std::vector<bool>{true, false});
}

TEST_CASE("tick labels: boxes that only touch edge to edge do not overlap",
          "[bed_mesh][tick_labels]") {
    CHECK(kept_flags({make_box(0, 0, 10, 10), make_box(11, 0, 20, 10), make_box(0, 11, 10, 20)}) ==
          std::vector<bool>{true, true, true});
}

TEST_CASE("tick labels: a dropped box does not hide the one behind it", "[bed_mesh][tick_labels]") {
    // B overlaps A and is dropped; C overlaps only B, so C stays.
    CHECK(kept_flags({make_box(0, 0, 10, 10), make_box(8, 0, 18, 10), make_box(16, 0, 26, 10)}) ==
          std::vector<bool>{true, false, true});
}

TEST_CASE("tick labels: overlap on one axis alone is no overlap", "[bed_mesh][tick_labels]") {
    CHECK(kept_flags({make_box(0, 0, 10, 10), make_box(5, 50, 15, 60)}) ==
          std::vector<bool>{true, true});
}

TEST_CASE("tick labels: no boxes is fine", "[bed_mesh][tick_labels]") {
    CHECK(kept_flags({}).empty());
}
