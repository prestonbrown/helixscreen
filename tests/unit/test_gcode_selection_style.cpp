// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/gcode_selection_style.h"

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

TEST_CASE("how an excluded, selected or travel segment looks", "[gcode_selection_style]") {
    // The tag is the opacity byte; the hatch and rim passes find segments by it. A selected
    // exclusion stays grey but takes the selection tag, so it can be picked to un-exclude.
    // Travels are never selection-tagged: they cut across the interior and would widen the
    // rim to a bounding box.
    struct Row {
        bool excluded, highlighted, extrusion;
        bool grey, tagged;
        int opa;
    };
    const Row rows[] = {
        {false, false, true, false, false, 255},
        {true, false, true, true, true, kExcludedAlpha},
        {true, false, false, true, true, kExcludedAlpha},
        {false, true, true, false, true, kSelectedAlpha},
        {true, true, true, true, true, kSelectedAlpha},
        {false, true, false, false, false, 255},
    };
    for (const auto& r : rows) {
        CAPTURE(r.excluded, r.highlighted, r.extrusion);
        const auto s = selection::resolve(r.excluded, r.highlighted, r.extrusion);
        CHECK(s.grey == r.grey);
        CHECK(s.tagged == r.tagged);
        CHECK(static_cast<int>(s.opa) == r.opa);
    }
}

TEST_CASE("excluded_grey drops the hue and keeps the shading", "[gcode_selection_style]") {
    const uint32_t bright = selection::excluded_grey(0x00C8FF);
    const uint32_t dark = selection::excluded_grey(0x003240);
    for (uint32_t g : {bright, dark}) {
        CAPTURE(g);
        REQUIRE(((g >> 16) & 0xFF) == (g & 0xFF));
        REQUIRE(((g >> 8) & 0xFF) == (g & 0xFF));
    }
    REQUIRE((bright & 0xFF) > (dark & 0xFF));
    // The floor keeps black filament off the dark background.
    REQUIRE((selection::excluded_grey(0x000000) & 0xFF) ==
            static_cast<uint32_t>(selection::kExcludedGreyFloor));
}

TEST_CASE("the selection rim is measured in screen pixels", "[gcode_selection_style]") {
    for (int w : {128, 321, 480, 800, 1920}) {
        CAPTURE(w);
        REQUIRE(selection::outline_width_px(w) >= 1);
    }
    REQUIRE(selection::outline_width_px(320) < selection::outline_width_px(800));
    REQUIRE(selection::outline_width_px(selection::kSmallPanelWidthPx) ==
            selection::kOutlineSmallPanelPx);
    REQUIRE(selection::outline_width_px(selection::kSmallPanelWidthPx + 1) ==
            selection::kOutlinePx);

    // The GLES renderer strokes its readback: 2x for stills, half resolution while moving.
    CHECK(selection::outline_width_px_scaled(368, 736) == 2 * selection::outline_width_px(368));
    CHECK(selection::outline_width_px_scaled(390, 390) == selection::outline_width_px(390));
    CHECK(selection::outline_width_px_scaled(319, 159) >= 1); // 0.498 px must not round away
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
