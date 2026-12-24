// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_switcher_layout.cpp
 * @brief The layout decision behind the home tool switcher and its picker grid
 *
 * The content boxes are the ones the tile measures at 800x480 and 480x272 for
 * each grid span.
 */

#include "../test_helpers/sample_checks.h"
#include "src/ui/panel_widgets/tool_switcher_layout.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::decide_tool_switcher_layout;
using helix::ToolSwitcherLayout;

namespace {

constexpr int kMin = 48;
constexpr int kGap = 2;

struct Fonts {
    int body;
    int small;
};
constexpr Fonts kFonts800{18, 16};
constexpr Fonts kFonts480{12, 10};

struct Box {
    const char* name;
    int w;
    int h;
};

constexpr Box k800_2x1{"800x480 2x1", 214, 93};

constexpr Box k800_2x2{"800x480 2x2", 214, 211};

constexpr Box k480_2x2{"480x272 2x2", 130, 118};

constexpr helix::ToolSwitcherActions kPark{true, false};

ToolSwitcherLayout layout_with(int heads, int w, int h, helix::ToolSwitcherActions actions,
                               Fonts f = kFonts800) {
    return decide_tool_switcher_layout(heads, w, h, kMin, kGap, f.body, f.small, actions);
}

} // namespace

TEST_CASE("Tool switcher layout: a detail block fits under a tall rail", "[tool_switcher][1784]") {
    struct Row {
        const char* name;
        int heads;
        Box box;
        Fonts fonts;
        bool detail;
    };
    const Row table[] = {
        {"tall rail", 5, k800_2x2, kFonts800, true},
        {"one-row tile", 2, k800_2x1, kFonts800, false},
        {"nothing left under the rail", 4, k480_2x2, kFonts480, false},
    };
    for (const Row& row : table) {
        INFO(row.name);
        const ToolSwitcherLayout l = layout_with(row.heads, row.box.w, row.box.h, kPark, row.fonts);
        CHECK(l.detail == row.detail);
        CHECK((l.rail_h < row.box.h) == row.detail);
        CHECK(l.cell_h >= kMin);
    }
}

TEST_CASE("Tool switcher detail order: the mounted head leads, the others follow by index",
          "[tool_switcher][1784]") {
    using helix::tool_switcher_detail_order;
    CHECK(tool_switcher_detail_order(4, 2) == std::vector<int>{2, 0, 1, 3});
    CHECK(tool_switcher_detail_order(4, 0) == std::vector<int>{0, 1, 2, 3});
    // An empty carriage puts its own line where the mounted head would be.
    CHECK(tool_switcher_detail_order(3, -1) ==
          std::vector<int>{helix::kToolSwitcherEmptyCarriageRow, 0, 1, 2});
    // An index past the list names no head: no line claims to be mounted.
    CHECK(tool_switcher_detail_order(3, 7) == std::vector<int>{0, 1, 2});
    CHECK(tool_switcher_detail_order(0, -1).empty());
}

TEST_CASE("Tool picker: cells shrink to the touch floor, then the grid scrolls",
          "[tool_switcher][picker]") {
    using helix::fit_tool_picker_grid;
    struct Row {
        const char* name;
        int heads;
        int w;
        int h;
        int cols;
        int rows;
        int cell;
        int max_height;
        bool scrolls;
    };
    // 760x350 is the room on 800x480, 440x120 on 480x272.
    const Row table[] = {
        {"one head", 1, 760, 350, 1, 1, 72, 72, false},
        {"four heads", 4, 760, 350, 2, 2, 72, 146, false},
        {"eight heads", 8, 760, 350, 4, 2, 72, 146, false},
        {"twelve heads", 12, 760, 350, 4, 3, 72, 220, false},
        {"small screen shrinks", 6, 440, 120, 3, 2, 59, 120, false},
        {"small screen scrolls whole rows", 12, 440, 120, 4, 3, 48, 98, true},
        {"narrow box drops columns", 6, 2 * kMin + kGap, 400, 2, 3, 48, 148, false},
    };
    for (const Row& row : table) {
        INFO(row.name);
        const auto g = fit_tool_picker_grid(row.heads, row.w, row.h, kMin, kGap, 72);
        CHECK(g.cols == row.cols);
        CHECK(g.rows == row.rows);
        CHECK(g.cell == row.cell);
        CHECK(g.width == row.cols * row.cell + (row.cols - 1) * kGap);
        CHECK(g.max_height == row.max_height);
        CHECK(g.scrolls == row.scrolls);
    }
    CHECK(fit_tool_picker_grid(0, 440, 150, kMin, kGap, 72).cols == 0);

    helix::test::SampleChecks samples;
    std::size_t grids = 0;
    for (int heads = 1; heads <= 12; heads++) {
        for (int w = 40; w <= 500; w += 23) {
            for (int h = 40; h <= 400; h += 23) {
                const auto g = fit_tool_picker_grid(heads, w, h, kMin, kGap, 72);
                INFO(heads << " heads on " << w << "x" << h);
                SAMPLE_REQUIRE(samples, g.cell >= kMin, heads);
                SAMPLE_REQUIRE(samples, g.cols * g.rows >= heads, heads);
                grids++;
            }
        }
    }
    REQUIRE(grids == 12 * 21 * 16);
    samples.done(2 * grids);
}

// The filament band and the cell state

TEST_CASE("feeder_label_form: the fullest label that fits, else the lock alone",
          "[tool_switcher][feeder]") {
    // The action needs 80 px, "Feeder" 44.
    CHECK(helix::feeder_label_form(120, 80, 44) == helix::FeederLabelForm::Long);
    CHECK(helix::feeder_label_form(80, 80, 44) == helix::FeederLabelForm::Long);
    CHECK(helix::feeder_label_form(79, 80, 44) == helix::FeederLabelForm::Short);
    CHECK(helix::feeder_label_form(44, 80, 44) == helix::FeederLabelForm::Short);
    CHECK(helix::feeder_label_form(43, 80, 44) == helix::FeederLabelForm::Icon);
    CHECK(helix::feeder_label_form(0, 80, 44) == helix::FeederLabelForm::Icon);
}
