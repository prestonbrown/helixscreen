// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Controls "Calibration & Tools" grid refits its visible tiles to its own
// size, so no tile lands in a row the card clips. At the test display's
// 800x480 the card is wide: up to 4 tiles lay out 2x2, 5-6 as 3x2, 7 as 4x2.

#include "controls_panel_fixture.h"
#include "standard_macros.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

struct GridShape {
    int visible = 0;
    int rows = 0;
    int max_columns = 0;
    bool all_inside = true;
    /// The rows of tiles and their gaps take up the grid's height, to within
    /// the pixel per row that whole-pixel tiles may leave over.
    bool fills_height = false;
};

class ControlsCalibGridFixture : public ControlsPanelFixture {
  public:
    void set(const char* name, int value) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, value);
    }

    GridShape shape() {
        settle();
        lv_obj_t* grid = lv_obj_find_by_name(panel_obj, "calib_tools_grid");
        REQUIRE(grid != nullptr);
        lv_area_t g;
        lv_obj_get_coords(grid, &g);

        GridShape out;
        std::multiset<int32_t> row_tops;
        for (uint32_t i = 0; i < lv_obj_get_child_count(grid); ++i) {
            lv_obj_t* tile = lv_obj_get_child(grid, static_cast<int32_t>(i));
            if (lv_obj_is_hidden(tile)) {
                continue;
            }
            lv_area_t t;
            lv_obj_get_coords(tile, &t);
            out.visible++;
            row_tops.insert(t.y1);
            if (t.y2 > g.y2 || t.x2 > g.x2) {
                out.all_inside = false;
            }
        }
        std::set<int32_t> rows(row_tops.begin(), row_tops.end());
        out.rows = static_cast<int>(rows.size());
        int32_t min_h = INT32_MAX;
        for (uint32_t i = 0; i < lv_obj_get_child_count(grid); ++i) {
            lv_obj_t* tile = lv_obj_get_child(grid, static_cast<int32_t>(i));
            if (!lv_obj_is_hidden(tile)) {
                min_h = std::min(min_h, lv_obj_get_height(tile));
            }
        }
        const int32_t gap = lv_obj_get_style_pad_row(grid, LV_PART_MAIN);
        out.fills_height = out.rows > 0 && out.rows * min_h + (out.rows - 1) * gap >=
                                               lv_obj_get_content_height(grid) - out.rows;
        for (int32_t y : rows) {
            out.max_columns = std::max(out.max_columns, static_cast<int>(row_tops.count(y)));
        }
        return out;
    }

    lv_obj_t* grid() {
        lv_obj_t* g = lv_obj_find_by_name(panel_obj, "calib_tools_grid");
        REQUIRE(g != nullptr);
        return g;
    }

    /// Pin the grid to a box of its own, as a different card shape would give it.
    void resize_grid(int32_t w, int32_t h) {
        lv_obj_set_flex_grow(grid(), 0);
        lv_obj_set_size(grid(), w, h);
        settle();
        // The resize lays the grid out, which refits it, which lays it out once more.
        settle();
    }

    /// Whether the caption under the Bed Mesh glyph is shown.
    bool bed_mesh_label_shown() {
        lv_obj_t* label = find_label(grid(), "Bed Mesh");
        REQUIRE(label != nullptr);
        return !lv_obj_is_hidden(label);
    }

    static lv_obj_t* find_label(lv_obj_t* obj, const char* text) {
        if (lv_obj_check_type(obj, &lv_label_class)) {
            const char* t = lv_label_get_text(obj);
            if (t && std::string(t) == text) {
                return obj;
            }
        }
        for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
            if (lv_obj_t* hit = find_label(lv_obj_get_child(obj, static_cast<int32_t>(i)), text)) {
                return hit;
            }
        }
        return nullptr;
    }

    /// Bed Mesh, Z Calibration and Service Mode are always shown; each flag adds
    /// one tile. Service Mode takes a cell like any other, so it counts.
    /// Beta features stay off: no tile depends on them.
    void show(int qgl, int z_tilt, int pa, int screws, int tool_offsets) {
        set("show_beta_features", 0);
        set("printer_has_tool_offset_cal", tool_offsets);
        set("hide_manual_z_calibration", 0);
        set("printer_has_qgl", qgl);
        set("printer_has_z_tilt", z_tilt);
        set("printer_has_pa_cal", pa);
        set("printer_has_screws_tilt", screws);
    }
};

} // namespace

TEST_CASE_METHOD(ControlsCalibGridFixture,
                 "Controls calibration grid picks columns from the visible tile count",
                 "[controls][calib-grid]") {
    // fills and captions are -1 on the shapes that do not pin them.
    struct Row {
        const char* name;
        int pa, screws, tool_offsets;
        int box_w, box_h, gap; // 0: the card's own
        int visible, rows, columns, fills, captions;
    };
    const Row row = GENERATE(Row{"4 tiles, narrowed from 6", 0, 0, 0, 0, 0, 0, 4, 2, 2, -1, -1},
                             Row{"6 tiles", 1, 1, 0, 0, 0, 0, 6, 2, 3, 1, 1},
                             Row{"7 tiles", 1, 1, 1, 0, 0, 0, 7, 2, 4, -1, -1},
                             Row{"a tall grid", 1, 1, 0, 220, 300, 0, 6, 3, 2, 1, 1},
                             Row{"too small for captions", 1, 1, 0, 120, 80, 0, 6, 0, 0, -1, 0},
                             Row{"wide gaps", 1, 1, 0, 266, 241, 12, 6, 0, 0, 1, -1});
    INFO(row.name);
    build();
    show(1, 0, 1, 1, 0);
    REQUIRE(shape().max_columns == 3);
    show(1, 0, row.pa, row.screws, row.tool_offsets);
    if (row.gap) {
        lv_obj_set_style_pad_column(grid(), row.gap, LV_PART_MAIN);
        lv_obj_set_style_pad_row(grid(), row.gap, LV_PART_MAIN);
    }
    if (row.box_w) {
        resize_grid(row.box_w, row.box_h);
    }

    const GridShape s = shape();
    CHECK(s.visible == row.visible);
    CHECK(s.all_inside);
    if (row.rows) {
        CHECK(s.rows == row.rows);
        CHECK(s.max_columns == row.columns);
    } else {
        CHECK(s.rows * s.max_columns >= row.visible);
    }
    if (row.fills >= 0) {
        CHECK(s.fills_height);
    }
    if (row.captions >= 0) {
        CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "calib_grid_labels")) == row.captions);
        CHECK(bed_mesh_label_shown() == (row.captions == 1));
    }
}

TEST_CASE_METHOD(ControlsCalibGridFixture,
                 "Controls Z Calibration steps aside for a full tool offset routine with beta off",
                 "[controls][calib-grid][tool_offsets]") {
    build();
    show(0, 0, 0, 0, 1);

    settle();
    CHECK_FALSE(hidden_in_panel("btn_tool_offsets"));
    CHECK_FALSE(hidden_in_panel("btn_z_calibration"));

    set("hide_manual_z_calibration", 1);
    settle();
    CHECK(hidden_in_panel("btn_z_calibration"));
    CHECK_FALSE(hidden_in_panel("btn_tool_offsets"));

    set("printer_has_tool_offset_cal", 0);
    settle();
    CHECK_FALSE(hidden_in_panel("btn_z_calibration"));
    CHECK(hidden_in_panel("btn_tool_offsets"));
    set("hide_manual_z_calibration", 0);
}

TEST_CASE_METHOD(ControlsCalibGridFixture,
                 "Controls Z Calibration steps aside where it would end on one head's own offset",
                 "[controls][calib-grid][per_head]") {
    build();
    show(0, 0, 0, 0, 0);

    set("z_offset_cal_refused", 0);
    settle();
    CHECK_FALSE(hidden_in_panel("btn_z_calibration"));

    set("z_offset_cal_refused", 1);
    settle();
    CHECK(hidden_in_panel("btn_z_calibration"));
    set("z_offset_cal_refused", 0);
}

TEST_CASE_METHOD(ControlsCalibGridFixture, "Controls at 480x272 moves QGL to Quick Actions",
                 "[controls][calib-grid][layout]") {
    // The dense 480x272 dashboard is the landscape MICRO tier; 272x480 portrait
    // shares the tier but keeps the standard layout.
    const bool micro = GENERATE(false, true);
    INFO("micro=" << micro);
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int bp_before = lv_subject_get_int(bp);
    lv_subject_set_int(bp, micro ? 0 : bp_before);

    build();
    show(1, 0, 0, 0, 0);
    settle();

    CHECK(hidden_in_panel("btn_qgl") == micro);

    lv_obj_t* quick = lv_obj_find_by_name(panel_obj, "btn_qgl_quick");
    CHECK((quick != nullptr) == micro);
    if (quick) {
        CHECK_FALSE(lv_obj_is_hidden(quick));
    }

    lv_subject_set_int(bp, bp_before);
}

TEST_CASE_METHOD(ControlsCalibGridFixture,
                 "Controls Nozzle Offset tile shows only once a macro is assigned",
                 "[controls][calib-grid][nozzle_offset_cal]") {
    auto& macros = StandardMacros::instance();
    macros.set_macro(StandardMacroSlot::NozzleOffsetCal, "");
    build();
    show(0, 0, 0, 0, 0);

    settle();
    CHECK(hidden_in_panel("btn_nozzle_offset"));
    const int without = shape().visible;

    macros.set_macro(StandardMacroSlot::NozzleOffsetCal, "CALIBRATE_Z_EDDY");
    settle();
    CHECK_FALSE(hidden_in_panel("btn_nozzle_offset"));
    CHECK(shape().visible == without + 1);

    macros.set_macro(StandardMacroSlot::NozzleOffsetCal, "");
    settle();
    CHECK(hidden_in_panel("btn_nozzle_offset"));
}
