// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "printer_excluded_objects_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using Catch::Approx;
using namespace helix;

TEST_CASE("exclude_object status parse", "[exclude_object][geometry]") {
    PrinterExcludedObjectsState state;
    state.init_subjects(false);

    state.update_from_status(nlohmann::json::parse(R"({"exclude_object": {
        "objects": [
            {"name": "part_a", "center": [10, 20], "polygon": [[0, 0], ["x", 5], [30, 40]]},
            {"name": "part_b"},
            {"name": "part_c", "center": [1, 1], "polygon": [["x", "y"]]},
            {"center": [1, 1]},
            7
        ],
        "excluded_objects": ["part_a", 3],
        "current_object": "part_a"
    }})"));

    REQUIRE(state.get_defined_objects().size() == 3);
    CHECK(state.get_excluded_objects() == std::unordered_set<std::string>{"part_a"});
    CHECK(state.get_current_object() == "part_a");

    auto a = state.get_object_geometry("part_a");
    REQUIRE(a.has_value());
    CHECK(a->has_center);
    CHECK(a->center.x == Approx(10.0f));
    CHECK(a->center.y == Approx(20.0f));
    // The non-numeric point is skipped: it neither throws nor moves the bbox.
    CHECK(a->has_bbox);
    CHECK(a->polygon.size() == 2);
    CHECK(a->bbox_min.x == Approx(0.0f));
    CHECK(a->bbox_min.y == Approx(0.0f));
    CHECK(a->bbox_max.x == Approx(30.0f));
    CHECK(a->bbox_max.y == Approx(40.0f));

    auto b = state.get_object_geometry("part_b");
    REQUIRE(b.has_value());
    CHECK_FALSE(b->has_center);
    CHECK_FALSE(b->has_bbox);

    // A polygon with no usable point gives no bbox.
    auto c = state.get_object_geometry("part_c");
    REQUIRE(c.has_value());
    CHECK(c->has_center);
    CHECK_FALSE(c->has_bbox);

    SECTION("a null current_object clears it") {
        state.update_from_status(
            nlohmann::json::parse(R"({"exclude_object": {"current_object": null}})"));
        CHECK(state.get_current_object().empty());
        CHECK(state.get_defined_objects().size() == 3);
    }

    SECTION("a frame without exclude_object changes nothing") {
        state.update_from_status(nlohmann::json::parse(R"({"toolhead": {}})"));
        CHECK(state.get_current_object() == "part_a");
        CHECK(state.get_defined_objects().size() == 3);
    }

    state.deinit_subjects();
}

namespace {

std::vector<glm::vec2> square(float x, float y, float side) {
    return {{x, y}, {x + side, y}, {x + side, y + side}, {x, y + side}};
}

} // namespace

TEST_CASE("Excluded work share", "[exclude_object][geometry][eta]") {
    PrinterExcludedObjectsState state;
    state.init_subjects();

    SECTION("nothing defined is nothing excluded") {
        state.set_excluded_objects({"ghost"});
        CHECK(state.excluded_work_share() == 0.0);
    }

    SECTION("outlines weight the share by footprint") {
        // 100 mm2 beside 400 mm2: the small part is a fifth of the work, not half.
        state.set_defined_objects_with_geometry({
            PrinterExcludedObjectsState::make_object_info("small", std::nullopt, square(0, 0, 10)),
            PrinterExcludedObjectsState::make_object_info("large", std::nullopt,
                                                          square(50, 50, 20)),
        });
        state.set_excluded_objects({"small"});
        CHECK(state.excluded_work_share() == Approx(0.2));
    }

    SECTION("one missing outline falls back to counting objects") {
        state.set_defined_objects_with_geometry({
            PrinterExcludedObjectsState::make_object_info("small", std::nullopt, square(0, 0, 10)),
            PrinterExcludedObjectsState::make_object_info("large", std::nullopt,
                                                          square(50, 50, 20)),
            PrinterExcludedObjectsState::make_object_info("bare", std::nullopt, {}),
            PrinterExcludedObjectsState::make_object_info("other", std::nullopt, {}),
        });
        state.set_excluded_objects({"small", "bare", "other"});
        CHECK(state.excluded_work_share() == Approx(0.75));
    }
}
