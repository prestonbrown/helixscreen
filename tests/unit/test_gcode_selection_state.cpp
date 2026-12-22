// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/gcode_selection_state.h"

#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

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

TEST_CASE("classification survives a table that grows", "[gcode_selection_state]") {
    // In streaming mode the merged name table grows as layers load.
    SelectionState s;
    s.set_highlighted({"late_arrival"});
    s.rebuild_index_map({"cube_1"});
    REQUIRE_FALSE(s.classify(1).highlighted);
    s.rebuild_index_map({"cube_1", "late_arrival"});
    REQUIRE(s.classify(1).highlighted);
}

TEST_CASE("only a changed selection invalidates, and it invalidates the ghost too",
          "[gcode_selection_state]") {
    SelectionState s;
    // The ghost is what shows for most of a print, so both caches go.
    CHECK(s.set_highlighted({"cube_1"}) == InvalidationScope::SolidAndGhost);
    CHECK(s.set_highlighted({"cube_1"}) == InvalidationScope::Nothing);
    CHECK(s.set_excluded({"cube_2"}) == InvalidationScope::SolidAndGhost);
    CHECK(s.set_excluded({"cube_2"}) == InvalidationScope::Nothing);
    CHECK(s.any_highlighted());
    CHECK(s.set_highlighted({}) == InvalidationScope::SolidAndGhost);
    CHECK_FALSE(s.any_highlighted()); // gates the halo and shell passes
}

TEST_CASE("the highlight hash follows the set, not its order", "[gcode_selection_state]") {
    // The GLES renderer skips a frame when the hash is unchanged.
    SelectionState a, b;
    a.set_highlighted({"cube_1", "cube_2", "calicat"});
    b.set_highlighted({"calicat", "cube_1", "cube_2"});
    REQUIRE(a.highlighted_hash() == b.highlighted_hash());
    b.set_highlighted({"cube_2"});
    a.set_highlighted({"cube_1"});
    REQUIRE(a.highlighted_hash() != b.highlighted_hash());
}
