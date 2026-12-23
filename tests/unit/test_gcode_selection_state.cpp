// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/gcode_selection_state.h"
#include "../../include/gcode_selection_style.h"

#include <optional>
#include <unordered_set>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

TEST_CASE("classify resolves excluded, highlighted and support by name-table index",
          "[gcode_selection_state]") {
    SelectionState s;
    s.set_excluded({"cube_1", "cube_1_supp"});
    s.rebuild_index_map({"cube_1", "Tree_SUPPORT_raft", "calicat", "support", "cube_1_supp"});
    // A tap arrives long after the geometry loaded, so the setters refresh the map.
    s.set_highlighted({"calicat"});

    struct Row {
        int index;
        bool excluded, highlighted;
        std::optional<bool> support; ///< unknown past the table: a guess would stick in cache
    };
    const Row rows[] = {
        {0, true, false, false},          {1, false, false, true}, {2, false, true, false},
        {3, false, false, true},          {4, true, false, false}, // "supp" is not "support"
        {-1, false, false, false}, // purge lines, wipe towers: no object
        {99, false, false, std::nullopt},
    };
    for (const auto& r : rows) {
        CAPTURE(r.index);
        CHECK(s.classify(r.index).excluded == r.excluded);
        CHECK(s.classify(r.index).highlighted == r.highlighted);
        CHECK(s.is_support(r.index) == r.support);
    }
}

TEST_CASE("bracket arm: 20% of the shortest edge, at most 5mm, 0 means do not draw",
          "[gcode_selection_style]") {
    const std::pair<glm::vec3, float> boxes[] = {
        {{20.0f, 30.0f, 40.0f}, 4.0f},
        {{200.0f, 200.0f, 200.0f}, 5.0f},
        {{0.001f, 0.001f, 0.001f}, 0.0f},
    };
    for (const auto& [size, arm] : boxes) {
        CAPTURE(size.x);
        const AABB box{glm::vec3(0.0f), size};
        CHECK(selection::bracket_arm_length(box) == Catch::Approx(arm));
    }
    AABB empty; // infinite edges
    REQUIRE(empty.is_empty());
    CHECK(selection::bracket_arm_length(empty) == 0.0f);
}
