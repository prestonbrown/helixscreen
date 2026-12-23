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
using helix::ToolSwitcherMode;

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

constexpr Box k800_1x1{"800x480 1x1", 95, 93};
constexpr Box k800_2x1{"800x480 2x1", 214, 93};
constexpr Box k800_1x2{"800x480 1x2", 95, 211};
constexpr Box k800_2x2{"800x480 2x2", 214, 211};
constexpr Box k480_2x1{"480x272 2x1", 130, 52};
constexpr Box k480_1x2{"480x272 1x2", 58, 118};
constexpr Box k480_2x2{"480x272 2x2", 130, 118};
// An eight-track strip one cell tall: 2x1 plus two more cells of 119 px pitch.
constexpr Box k800_4x1{"800x480 4x1", 214 + 2 * 119, 93};

constexpr helix::ToolSwitcherActions kNoActions{false, false};
constexpr helix::ToolSwitcherActions kPark{true, false};
constexpr helix::ToolSwitcherActions kParkFeeder{true, true};
constexpr helix::ToolSwitcherActions kFeederOnly{false, true};

ToolSwitcherLayout layout_with(int heads, int w, int h, helix::ToolSwitcherActions actions,
                               Fonts f = kFonts800) {
    return decide_tool_switcher_layout(heads, w, h, kMin, kGap, f.body, f.small, actions);
}

const char* mode_name(ToolSwitcherMode m) {
    switch (m) {
    case ToolSwitcherMode::RailWithActions:
        return "RailWithActions";
    case ToolSwitcherMode::Rail:
        return "Rail";
    case ToolSwitcherMode::Pair:
        return "Pair";
    case ToolSwitcherMode::Single:
        return "Single";
    }
    return "?";
}

} // namespace

TEST_CASE("Tool switcher layout: mode and grid per head count, tile and actions",
          "[tool_switcher][1784][feeder]") {
    using M = ToolSwitcherMode;
    constexpr M kRa = M::RailWithActions, R = M::Rail, P = M::Pair, S = M::Single;
    struct Row {
        int heads;
        Box box;
        helix::ToolSwitcherActions actions;
        M mode;
        int cols;
        int rows;
    };
    const Row table[] = {
        {0, k800_2x2, kPark, S, 1, 1},
        {1, k800_2x2, kPark, kRa, 2, 1},
        {2, k800_1x1, kPark, S, 1, 1},
        {2, k800_2x1, kPark, kRa, 3, 1},
        {2, k800_1x2, kPark, kRa, 1, 3},
        {2, k480_2x1, kPark, R, 2, 1},
        {2, k480_1x2, kPark, R, 1, 2},
        {4, k800_2x1, kPark, R, 4, 1},
        {4, k800_1x2, kPark, R, 1, 4},
        {4, k800_2x2, kPark, kRa, 3, 2},
        {4, k480_2x1, kPark, P, 2, 1},
        {4, k480_2x2, kPark, R, 2, 2},
        {5, k800_1x1, kPark, S, 1, 1},
        {5, k800_2x1, kPark, P, 2, 1},
        {5, k800_1x2, kPark, P, 1, 2},
        {5, k800_2x2, kPark, kRa, 3, 2},
        {16, k800_2x2, kPark, R, 4, 4},
        // With no Park there is no Park cell and no Pair.
        {2, k800_2x1, kNoActions, R, 2, 1},
        {5, k800_2x2, kNoActions, R, 3, 2},
        {5, k800_2x1, kNoActions, S, 1, 1},
        // The feeder is a cell of its own, counted before a rail is chosen.
        {6, k800_4x1, kParkFeeder, kRa, 8, 1},
        {6, k800_4x1, kPark, kRa, 7, 1},
        {7, k800_4x1, kParkFeeder, kRa, 9, 1},
        {8, k800_4x1, kParkFeeder, R, 8, 1},
        {8, k800_4x1, kPark, kRa, 9, 1},
        {6, k800_2x1, kParkFeeder, P, 2, 1},
        {6, k800_2x1, kFeederOnly, S, 1, 1},
        {2, k800_2x1, kFeederOnly, kRa, 3, 1},
        {6, k800_2x2, kParkFeeder, kRa, 4, 2},
    };
    for (const Row& row : table) {
        const ToolSwitcherLayout l = layout_with(row.heads, row.box.w, row.box.h, row.actions);
        INFO(row.heads << " heads, " << row.box.name << ", " << row.actions.cells()
                       << " actions: got " << mode_name(l.mode) << " " << l.cols << "x" << l.rows);
        CHECK(l.mode == row.mode);
        CHECK(l.cols == row.cols);
        CHECK(l.rows == row.rows);
    }
}

TEST_CASE("Tool switcher layout: no mode yields a cell under the touch floor",
          "[tool_switcher][1784]") {
    helix::test::SampleChecks samples;
    int layouts = 0;
    for (const bool park : {true, false}) {
        for (int heads = 1; heads <= 16; heads++) {
            for (int w = 40; w <= 260; w += 6) {
                for (int h = 40; h <= 260; h += 6) {
                    layouts++;
                    const ToolSwitcherLayout l = decide_tool_switcher_layout(
                        heads, w, h, kMin, kGap, 18, 16, helix::ToolSwitcherActions{park, false});
                    INFO(heads << " heads on " << w << "x" << h << (park ? "" : ", no Park") << ": "
                               << mode_name(l.mode) << " " << l.cell_w << "x" << l.cell_h);
                    if (l.mode == ToolSwitcherMode::Single && (w < kMin || h < kMin)) {
                        SAMPLE_REQUIRE(samples, l.cell_w == w, heads * 100000 + w * 400 + h);
                        SAMPLE_REQUIRE(samples, l.cell_h == h, heads * 100000 + w * 400 + h);
                        continue;
                    }
                    SAMPLE_REQUIRE(samples, l.cell_w >= kMin, heads * 100000 + w * 400 + h);
                    SAMPLE_REQUIRE(samples, l.cell_h >= kMin, heads * 100000 + w * 400 + h);
                    SAMPLE_REQUIRE(samples, l.rail_h <= h, heads * 100000 + w * 400 + h);
                    SAMPLE_REQUIRE(samples,
                                   (park || (l.mode != ToolSwitcherMode::Pair &&
                                             l.mode != ToolSwitcherMode::RailWithActions)),
                                   heads * 100000 + w * 400 + h);
                }
            }
        }
    }
    // Two parks, sixteen head counts and 37 by 37 sizes.
    CHECK(layouts == 2 * 16 * 37 * 37);
}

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

TEST_CASE("Tool switcher detail rows: a body line, then small lines, dropped whole",
          "[tool_switcher][1784]") {
    using helix::tool_switcher_detail_rows_that_fit;
    // 20 + 16 + 16 = 52: three rows fit 52 px exactly, not 51.
    CHECK(tool_switcher_detail_rows_that_fit(5, 52, 20, 16) == 3);
    CHECK(tool_switcher_detail_rows_that_fit(5, 51, 20, 16) == 2);
    // The first row is the body line: 19 px holds nothing.
    CHECK(tool_switcher_detail_rows_that_fit(5, 19, 20, 16) == 0);
    // Never more rows than there are.
    CHECK(tool_switcher_detail_rows_that_fit(2, 500, 20, 16) == 2);
}

TEST_CASE("Tool picker: at most three columns up to six heads, four beyond, rows balanced",
          "[tool_switcher][picker]") {
    using helix::tool_picker_columns;
    // The fewest rows the cap allows, then the fewest columns that fill them:
    // 4 is 2x2 rather than 3+1, 9 is 3x3 rather than 4+4+1.
    const int want[13] = {0, 1, 2, 3, 2, 3, 3, 4, 4, 3, 4, 4, 4};
    for (int heads = 1; heads <= 12; heads++) {
        INFO(heads << " heads");
        CHECK(tool_picker_columns(heads) == want[heads]);
    }
    // A screen too narrow for the cap balances under the columns it has.
    const auto narrow = helix::fit_tool_picker_grid(5, 2 * kMin + kGap, 400, kMin, kGap, 72);
    CHECK(narrow.cols == 2);
    CHECK(narrow.rows == 3);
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

TEST_CASE("Tool switcher cell state: a changer fault marks every head but the mounted one",
          "[tool_switcher][band]") {
    using helix::tool_switcher_cell_state;
    using S = helix::ToolSwitcherCellState;
    CHECK(tool_switcher_cell_state(1, 1, false) == S::Mounted);
    CHECK(tool_switcher_cell_state(0, 1, false) == S::Idle);
    CHECK(tool_switcher_cell_state(1, 1, true) == S::Mounted);
    CHECK(tool_switcher_cell_state(0, 1, true) == S::Fault);
    CHECK(tool_switcher_cell_state(2, 1, true) == S::Fault);
    // An empty carriage has no head to spare.
    CHECK(tool_switcher_cell_state(0, -1, true) == S::Fault);
    CHECK(tool_switcher_cell_state(0, -1, false) == S::Idle);
    // The XML compares these ints.
    CHECK(static_cast<int>(S::Mounted) == 1);
    CHECK(static_cast<int>(S::Fault) == 2);
}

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
