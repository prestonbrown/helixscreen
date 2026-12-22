// Copyright (C) 2025-2026 356C LLC
// TEST_MIRROR_OK: exercises LVGL's grid layout and patches/lvgl_grid_update_guard.patch — no
// HelixScreen header SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_grid_cell_out_of_range.cpp
 * @brief LVGL grid: out-of-range cells clamp to the grid, zero-track templates do not crash.
 *
 * item_repos() reads c->x[col_pos + col_span - 1] / c->y[row_pos + row_span - 1]
 * to position each grid child, and calc() sizes those arrays to col_num/row_num
 * only. LVGL clamps an out-of-range cell into the grid before reading them, so
 * the child lands exactly where the nearest in-range cell would put it.
 * helix_lvgl_anomaly() still reports the clamp through the log handler's
 * grid_update_cell_oob code: a bad cell means a bug in whatever produced it.
 *
 * patches/lvgl_grid_update_guard.patch makes calc_cols()/calc_rows() return LV_RESULT_INVALID on a
 * zero-track template ({LV_GRID_TEMPLATE_LAST} alone). Without it count_tracks()
 * returns 0, grid_align() evaluates `track_num - 1` as a uint32_t, and its
 * position loop walks ~4 billion entries off the heap (seen on a BIQU CB1 /
 * Voron 0.2 after a deferred thumbnail swap relaid a degenerate grid). Those
 * cases pass by surviving the forced layout: a regression SIGSEGVs the process.
 *
 * @see lib/lvgl/src/layouts/grid/lv_grid.c item_repos(), grid_align(), calc_cols()
 */

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "lvgl/lvgl.h"
#include "lvgl_log_handler.h"

#include <spdlog/spdlog.h>

#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

// Grid templates are stored by pointer (not copied) by LVGL, so they must
// outlive the container — keep them at static storage duration.
static const int32_t kEmptyDsc[] = {LV_GRID_TEMPLATE_LAST};
static const int32_t kTwoFrDsc[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
static const int32_t kOneFrDsc[] = {LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};

class GridCellOutOfRangeFixture : public LVGLTestFixture {
  public:
    // An odd size, so only a track stretching the child can produce the expected size.
    static constexpr int32_t kChildW = 37;
    static constexpr int32_t kChildH = 23;

    lv_obj_t* screen = nullptr;

    GridCellOutOfRangeFixture() {
        screen = lv_screen_active();
        lv_obj_clean(screen);
    }

    ~GridCellOutOfRangeFixture() {
        if (screen) {
            lv_obj_clean(screen);
        }
    }

    // Build a 2x1 grid holding one kChildW x kChildH child at the given cell;
    // lv_obj_update_layout() then runs item_repos() over it.
    lv_obj_t* make_grid_with_cell(int32_t col, int32_t col_span, int32_t row, int32_t row_span) {
        lv_obj_t* grid = lv_obj_create(screen);
        lv_obj_set_size(grid, 400, 300);
        lv_obj_set_grid_dsc_array(grid, kTwoFrDsc, kOneFrDsc); // 2 columns, 1 row
        lv_obj_set_layout(grid, LV_LAYOUT_GRID);

        lv_obj_t* child = lv_obj_create(grid);
        lv_obj_set_size(child, kChildW, kChildH);
        lv_obj_set_grid_cell(child, LV_GRID_ALIGN_STRETCH, col, col_span, LV_GRID_ALIGN_STRETCH,
                             row, row_span);
        return grid;
    }

    // Build a grid with the given templates and one child cell. calc() bails
    // before count_tracks() unless the grid has a child, so the child is what
    // reaches the zero-track path.
    lv_obj_t* make_grid_with_templates(const int32_t* col_dsc, const int32_t* row_dsc) {
        lv_obj_t* grid = lv_obj_create(screen);
        lv_obj_set_size(grid, 400, 300);
        lv_obj_set_grid_dsc_array(grid, col_dsc, row_dsc);
        lv_obj_set_layout(grid, LV_LAYOUT_GRID);
        lv_obj_t* child = lv_obj_create(grid);
        lv_obj_set_grid_cell(child, LV_GRID_ALIGN_STRETCH, 0, 1, LV_GRID_ALIGN_STRETCH, 0, 1);
        return grid;
    }

    // The grid's child sits and sizes exactly as one placed at the given in-range cell.
    void expect_clamped_to(lv_obj_t* grid, int32_t col, int32_t row) {
        lv_obj_t* reference = make_grid_with_cell(col, 1, row, 1);
        lv_obj_update_layout(screen);
        lv_obj_t* child = lv_obj_get_child(grid, 0);
        lv_obj_t* expected = lv_obj_get_child(reference, 0);
        REQUIRE(lv_obj_get_width(expected) != kChildW);
        CHECK(lv_obj_get_width(child) == lv_obj_get_width(expected));
        CHECK(lv_obj_get_height(child) == lv_obj_get_height(expected));
        CHECK(lv_obj_get_x(child) == lv_obj_get_x(expected));
        CHECK(lv_obj_get_y(child) == lv_obj_get_y(expected));
    }
};

TEST_CASE_METHOD(GridCellOutOfRangeFixture, "Grid child in a cell off the grid is held to its edge",
                 "[grid][regression][cell_oob]") {
    // A 2 column, 1 row grid.
    const struct {
        const char* name;
        int32_t col, col_span, row;
        int32_t held_col, held_row;
    } rows[] = {
        {"column past the end", 5, 1, 0, 1, 0},
        {"span running off the end", 1, 4, 0, 1, 0},
        {"row past the end", 0, 1, 9, 0, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        lv_obj_clean(screen);
        lv_obj_t* grid = make_grid_with_cell(row.col, row.col_span, row.row, 1);
        lv_obj_update_layout(screen);
        expect_clamped_to(grid, row.held_col, row.held_row);
    }
}

TEST_CASE("LVGL's cell clamp warnings report grid_update_cell_oob",
          "[grid][regression][cell_oob]") {
    for (const char* msg : {"item_repos: Column position was 5, setting to 1",
                            "item_repos: Row position was 9, setting to 0",
                            "item_repos: Column span is too large, limiting it to 1",
                            "item_repos: Row span is too large, limiting it to 1"}) {
        INFO(msg);
        const char* code = helix::logging::anomaly_code_for_warning(msg);
        REQUIRE(code != nullptr);
        CHECK(std::string(code) == "grid_update_cell_oob");
    }
}

TEST_CASE_METHOD(GridCellOutOfRangeFixture, "Grid with an empty template does not crash",
                 "[grid][regression][zero_track]") {
    const std::pair<const int32_t*, const int32_t*> templates[] = {
        {kEmptyDsc, kOneFrDsc}, {kOneFrDsc, kEmptyDsc}, {kEmptyDsc, kEmptyDsc}};
    for (const auto& dsc : templates) {
        lv_obj_clean(screen);
        make_grid_with_templates(dsc.first, dsc.second);
        lv_obj_update_layout(screen);
    }
    SUCCEED("Survived layout of every zero-track grid");
}
