// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolhead_layout.cpp
 * @brief decide_toolhead_layout() at each rung boundary and for each state, and the
 * axis text and position source it feeds.
 *
 * Run with: ./build/bin/helix-tests "[toolhead][layout]"
 */

#include "src/ui/panel_widgets/toolhead_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr RungNeeds kNeeds{rung_box(30, 20), rung_box(60, 20),  rung_box(44, 70),
                           rung_box(80, 70), rung_box(190, 80), rung_box(190, 170),
                           RungBox{}};

ToolheadVerdict layout_for(int w, int h, bool printing = false, bool homed = true) {
    ToolheadInput in;
    in.content_w = w;
    in.content_h = h;
    in.printing = printing;
    in.homed = homed;
    in.needs = kNeeds;
    return decide_toolhead_layout(in);
}

} // namespace

TEST_CASE("toolhead layout: each rung takes the largest box it holds", "[toolhead][layout]") {
    struct Row {
        int w, h;
        bool fits;
        SizeRung rung;
    };
    const Row rows[] = {
        {30, 20, true, SizeRung::Glance},
        {60, 20, true, SizeRung::Strip},
        {44, 70, true, SizeRung::Column},
        {80, 70, true, SizeRung::Cell},
        {190, 80, true, SizeRung::Wide},
        {190, 170, true, SizeRung::Full},
        // One pixel short of a rung keeps a smaller one.
        {189, 170, true, SizeRung::Cell},
        {190, 169, true, SizeRung::Wide},
        {79, 70, true, SizeRung::Strip},
        // A box that holds nothing does not fit.
        {29, 20, false, SizeRung::Glance},
        {30, 19, false, SizeRung::Glance},
    };
    for (const Row& row : rows) {
        CAPTURE(row.w, row.h);
        CHECK(layout_for(row.w, row.h).fits == row.fits);
        CHECK(layout_for(row.w, row.h).rung == row.rung);
    }
}

TEST_CASE("toolhead layout: each size and state shows its parts", "[toolhead][layout]") {
    struct Row {
        int w, h;
        bool printing, homed;
        const char* parts;
    };
    const Row rows[] = {
        {30, 20, false, true, "letters "},
        {30, 20, true, true, "z "},
        {60, 20, false, true, "letters "},
        {60, 20, true, true, "z "},
        {44, 70, false, true, "rows compact "},
        {44, 70, true, true, "rows compact "},
        {80, 70, true, true, "rows "},
        // Below Full there is no room for Home All, unhomed or not.
        {80, 70, false, false, "rows "},
        {190, 80, false, false, "plate "},
        {190, 80, true, true, "plate "},
        {190, 170, false, false, "plate home "},
        {190, 170, false, true, "plate "},
        {190, 170, true, false, "plate status "},
        {190, 170, true, true, "plate status "},
    };
    for (const Row& row : rows) {
        CAPTURE(row.w, row.h, row.printing, row.homed);
        const auto v = layout_for(row.w, row.h, row.printing, row.homed);
        std::string parts;
        const std::pair<bool, const char*> shown[] = {
            {v.show_letters, "letters "},   {v.show_z_only, "z "},    {v.show_rows, "rows "},
            {v.compact_values, "compact "}, {v.show_plate, "plate "}, {v.show_home_button, "home "},
            {v.show_status_row, "status "},
        };
        for (const auto& part : shown) {
            parts += part.first ? part.second : "";
        }
        CHECK(parts == row.parts);
    }
}

TEST_CASE("toolhead layout: axis text is a dash until the axis is homed", "[toolhead][layout]") {
    CHECK(format_toolhead_axis(Axis::X, 12750, false) == "--");
    CHECK(format_toolhead_axis(Axis::Z, 0, false) == "--");
    CHECK(format_toolhead_axis(Axis::X, 12750, true) == "127.5");
    CHECK(format_toolhead_axis(Axis::Y, -1000, true) == "-10.0");
    CHECK(format_toolhead_axis(Axis::Z, 2000, true) == "20.00");
    CHECK(format_toolhead_axis(Axis::Z, 25, true) == "0.25");
    // The half-cell-wide column drops decimals to fit.
    CHECK(format_toolhead_axis(Axis::X, 12750, true, true) == "128");
    CHECK(format_toolhead_axis(Axis::Y, -1000, true, true) == "-10");
    CHECK(format_toolhead_axis(Axis::Z, 2025, true, true) == "20.2");
    CHECK(format_toolhead_axis(Axis::X, 12750, false, true) == "--");
}

TEST_CASE("toolhead layout: the preset row needs Full plus its own height", "[toolhead][layout]") {
    ToolheadInput in;
    in.content_w = 190;
    in.needs = kNeeds;
    in.homed = true;
    in.presets_extra_h = 60;

    in.content_h = kNeeds.full.h + 60;
    CHECK(decide_toolhead_layout(in).rung == SizeRung::Full);
    CHECK(decide_toolhead_layout(in).show_presets);
    in.printing = true;
    CHECK(decide_toolhead_layout(in).show_presets);
    in.printing = false;

    in.content_h = kNeeds.full.h + 59;
    CHECK(decide_toolhead_layout(in).rung == SizeRung::Full);
    CHECK_FALSE(decide_toolhead_layout(in).show_presets);

    // Wide never has the row.
    in.content_h = kNeeds.full.h - 1;
    REQUIRE(decide_toolhead_layout(in).rung == SizeRung::Wide);
    CHECK_FALSE(decide_toolhead_layout(in).show_presets);
}

TEST_CASE("toolhead layout: the Move-here chip drops its label on a plate narrower than it",
          "[toolhead][layout]") {
    ToolheadInput in;
    in.needs = kNeeds;
    in.homed = true;
    in.labelled_chip_w = 150;
    in.wide_gap_w = 4;
    in.content_h = 100;

    // Wide halves the row with the values: a 290 box leaves the plate 143.
    in.content_w = 290;
    REQUIRE(decide_toolhead_layout(in).rung == SizeRung::Wide);
    CHECK(toolhead_plate_box_w(in, SizeRung::Wide) == 143);
    CHECK(decide_toolhead_layout(in).chip_icon_only);
    // A 304 box leaves exactly 150: the label fits.
    in.content_w = 304;
    CHECK_FALSE(decide_toolhead_layout(in).chip_icon_only);
}
