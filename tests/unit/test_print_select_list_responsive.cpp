// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The five list columns carry 370px of fixed width. On a 480px canvas the filename track takes
// the shortfall, and a starved track wraps its label into a row several hundred px tall.

#include "ui_panel_print_select.h"

#include "../test_fixtures.h"
#include "../test_helpers/scoped_breakpoint.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

lv_obj_t* by_name(lv_obj_t* root, const char* name) {
    lv_obj_t* w = lv_obj_find_by_name(root, name);
    REQUIRE(w != nullptr);
    return w;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "print-select list drops Size/Modified below MEDIUM",
                 "[ui_integration][print_select][responsive]") {
    REQUIRE(register_component("print_select_panel"));
    REQUIRE(register_component("print_file_list_row"));

    PrintSelectPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj = create_component("print_select_panel");
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    lv_obj_t* row = create_component("print_file_list_row");
    REQUIRE(row != nullptr);
    lv_obj_update_layout(test_screen());
    process_lvgl(20);

    // {header, row, shown on a narrow board}. Header and row cells live in different files.
    struct Column {
        lv_obj_t* header;
        lv_obj_t* cell;
        bool narrow;
    };
    const Column columns[] = {
        {by_name(panel_obj, "header_size"), by_name(row, "row_size"), false},
        {by_name(panel_obj, "header_modified"), by_name(row, "row_modified"), false},
        {by_name(panel_obj, "header_status"), by_name(row, "row_status"), true},
        {by_name(panel_obj, "header_print_time"), by_name(row, "row_print_time"), true}};

    for (const auto bp : {UiBreakpoint::Micro, UiBreakpoint::Tiny, UiBreakpoint::Small,
                          UiBreakpoint::Medium, UiBreakpoint::Large}) {
        CAPTURE(static_cast<int>(bp));
        helix::test::ScopedBreakpoint guard(bp);
        process_lvgl(5);
        const bool wide = bp == UiBreakpoint::Medium || bp == UiBreakpoint::Large;
        for (const Column& column : columns) {
            CAPTURE(lv_obj_get_name(column.cell));
            CHECK(lv_obj_is_hidden(column.header) == !(wide || column.narrow));
            CHECK(lv_obj_is_hidden(column.cell) == !(wide || column.narrow));
        }
    }
}

TEST_CASE_METHOD(XMLTestFixture, "print-select filename track has a floor",
                 "[ui_integration][print_select][responsive]") {
    REQUIRE(register_component("print_file_list_row"));

    lv_obj_t* row = create_component("print_file_list_row");
    REQUIRE(row != nullptr);

    // MEDIUM shows all five columns, so 370px of fixed width against a 300px row
    // leaves the grow track nothing to take. Without a floor LVGL clamps it to
    // zero and the label wraps, which is what turns a 28px row into a 280px one.
    helix::test::ScopedBreakpoint guard(UiBreakpoint::Medium);
    lv_obj_set_width(row, 300);
    lv_obj_update_layout(row);
    process_lvgl(5);

    lv_obj_t* filename = by_name(row, "row_filename");
    CHECK(lv_obj_get_width(filename) >= 120);
}
