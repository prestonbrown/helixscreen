// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_context_menu_row_width.cpp
 * @brief Context menu rows are tappable across their column, and the card fits the screen.
 *
 * LVGL flex has no cross-axis stretch, and `width="100%"` drops a child out of
 * its parent's content width, so the menu code sizes rows and places the card.
 */

#include "ui_ams_context_menu.h"
#include "ui_context_menu.h"

#include "../test_fixtures.h"
#include "ams_state.h"
#include "theme_manager.h"

#include <algorithm>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Drives the base-class show path against a real menu layout. The AMS menu is
// used because it has the widest mix of row lengths ("Load" vs "Spool Info") and
// is the one that overflows a real panel.
class BareContextMenu : public helix::ui::ContextMenu {
    HELIX_CONTEXT_MENU_KIND(BareContextMenu)

  protected:
    const char* xml_component_name() const override {
        return "ams_context_menu";
    }
    const char* menu_card_name() const override {
        return "context_menu";
    }
};

// Stands in for external-spool mode at the base-class contract: every action in
// the Filament group is hidden before the card is measured.
class EmptyFilamentColumnMenu : public BareContextMenu {
    // Not required to compile — the base already satisfies the pure virtual — but
    // active_as<> matches on the exact tag, so a derived menu must claim its own.
    HELIX_CONTEXT_MENU_KIND(EmptyFilamentColumnMenu)

  protected:
    void on_created(lv_obj_t* menu) override {
        // btn_preload and btn_clear_error are bound to subjects that outlive a test, so
        // they are hidden here rather than left to those subjects' current values.
        for (const char* name :
             {"btn_load", "btn_unload", "btn_purge", "btn_gate_check", "btn_preload",
              "btn_load_measured", "btn_clear_error", "btn_mount", "btn_park"}) {
            if (lv_obj_t* btn = lv_obj_find_by_name(menu, name))
                lv_obj_set_hidden(btn, true);
        }
    }
};

struct Row {
    int32_t width;
    int32_t container_content_w;
};

bool is_tappable(lv_obj_t* row) {
    return row && !lv_obj_is_hidden(row) && lv_obj_is_clickable(row) && lv_obj_get_height(row) >= 8;
}

void collect_from(lv_obj_t* container, std::vector<Row>& out) {
    const int32_t content_w = lv_obj_get_content_width(container);
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); i++) {
        lv_obj_t* row = lv_obj_get_child(container, i);
        if (is_tappable(row))
            out.push_back({lv_obj_get_width(row), content_w});
    }
}

// Rows live in the card AND one level down inside each column group, and a row
// belongs to whichever of those holds it — the two columns are not the same
// width, so "the card's width" is the wrong expectation for a row inside one.
std::vector<Row> tappable_rows(lv_obj_t* card) {
    std::vector<Row> rows;
    collect_from(card, rows);
    if (lv_obj_t* columns = lv_obj_find_by_name(card, "menu_columns")) {
        for (uint32_t i = 0; i < lv_obj_get_child_count(columns); i++) {
            lv_obj_t* col = lv_obj_get_child(columns, i);
            if (col && !lv_obj_is_hidden(col))
                collect_from(col, rows);
        }
    }
    return rows;
}

lv_obj_t* show_and_get_card(helix::ui::ContextMenu& menu, lv_obj_t* screen) {
    menu.set_click_point({100, 100});
    REQUIRE(menu.show_near_widget(screen, 0, screen));
    lv_obj_t* card = lv_obj_find_by_name(screen, "context_menu");
    REQUIRE(card != nullptr);
    lv_obj_update_layout(card);
    return card;
}

class RowWidthFixture : public XMLTestFixture {
  public:
    RowWidthFixture() {
        REQUIRE(register_component("ams_context_menu"));
        AmsState::instance().init_subjects(true);
        helix::ui::AmsContextMenu::init_subjects();
    }
};

} // namespace

// Stacked one above the other, the groups share one width: a row in the narrower
// group ("Load") must still reach the card's far edge, or a tap on its right end
// lands in dead space beside it.
TEST_CASE_METHOD(RowWidthFixture, "context menu: stacked groups' rows span the whole card",
                 "[ui][context_menu]") {
    ScopedResolution tall(lv_display_get_default(), 800, 1280);

    // Show Preload and Clear Error as well, so the narrower group holds four rows
    // whatever the other lane rows' defaults are.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_preload"), 2);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_clear_error"), 2);

    BareContextMenu menu;
    lv_obj_t* card = show_and_get_card(menu, test_screen());

    lv_obj_t* columns = lv_obj_find_by_name(card, "menu_columns");
    REQUIRE(columns != nullptr);
    REQUIRE(lv_obj_get_style_flex_flow(columns, LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);

    lv_area_t columns_area;
    lv_obj_get_coords(columns, &columns_area);

    int checked = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(columns); i++) {
        lv_obj_t* col = lv_obj_get_child(columns, i);
        if (!col || lv_obj_is_hidden(col))
            continue;
        for (uint32_t r = 0; r < lv_obj_get_child_count(col); r++) {
            lv_obj_t* row = lv_obj_get_child(col, r);
            if (!is_tappable(row))
                continue;
            lv_area_t row_area;
            lv_obj_get_coords(row, &row_area);
            INFO("column " << i << " row " << r << ": x " << row_area.x1 << ".." << row_area.x2
                           << ", groups x " << columns_area.x1 << ".." << columns_area.x2);
            CHECK(row_area.x1 == columns_area.x1);
            CHECK(row_area.x2 == columns_area.x2);
            checked++;
        }
    }
    CHECK(checked >= 4);

    menu.hide();
    process_lvgl(50);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_preload"), 0);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_clear_error"), 0);
}

// The clamp-order bug only bites when the card is taller than the backdrop, so
// shrink the screen until that is true however the columns lay out. A negative y is
// the failure: it puts the header and the first action off the top of the screen.
TEST_CASE_METHOD(RowWidthFixture, "context menu: card is never positioned off the top",
                 "[ui][context_menu]") {
    ScopedResolution shrink(lv_display_get_default(), 480, 200);

    BareContextMenu menu;
    lv_obj_t* card = show_and_get_card(menu, test_screen());

    lv_obj_t* backdrop = lv_obj_get_parent(card);
    REQUIRE(backdrop != nullptr);
    lv_area_t card_area;
    lv_area_t backdrop_area;
    lv_obj_get_coords(card, &card_area);
    lv_obj_get_coords(backdrop, &backdrop_area);

    INFO("card y1=" << card_area.y1 << " backdrop y1=" << backdrop_area.y1
                    << " card h=" << lv_obj_get_height(card));
    CHECK(card_area.y1 >= backdrop_area.y1);

    menu.hide();
    process_lvgl(50);
}

// A group whose actions were all hidden would otherwise render as a heading and a
// rule with nothing under them. The 1px rule is the trap here: a bare lv_obj is
// CLICKABLE by default, so a naive "has a clickable child" test keeps it alive.
TEST_CASE_METHOD(RowWidthFixture, "context menu: a column with no visible action is hidden",
                 "[ui][context_menu]") {
    // With both groups showing, both headings stay: they say which group is which.
    {
        BareContextMenu both;
        lv_obj_t* both_card = show_and_get_card(both, test_screen());
        for (const char* col_name : {"col_filament", "col_spool"}) {
            INFO("heading of " << col_name);
            lv_obj_t* col = lv_obj_find_by_name(both_card, col_name);
            REQUIRE(col != nullptr);
            REQUIRE_FALSE(lv_obj_is_hidden(col));
            lv_obj_t* col_heading = lv_obj_find_by_name(col, "col_heading");
            REQUIRE(col_heading != nullptr);
            CHECK_FALSE(lv_obj_is_hidden(col_heading));
        }
        both.hide();
        process_lvgl(50);
    }

    EmptyFilamentColumnMenu menu;
    lv_obj_t* card = show_and_get_card(menu, test_screen());

    lv_obj_t* col_filament = lv_obj_find_by_name(card, "col_filament");
    lv_obj_t* col_spool = lv_obj_find_by_name(card, "col_spool");
    REQUIRE(col_filament != nullptr);
    REQUIRE(col_spool != nullptr);

    CHECK(lv_obj_is_hidden(col_filament));
    CHECK_FALSE(lv_obj_is_hidden(col_spool));

    // The survivor is the only group left, so its heading is redundant with the card
    // header directly above it — the external-spool menu read "External Spool" and
    // then "Spool Info" one line down.
    lv_obj_t* heading = lv_obj_find_by_name(col_spool, "col_heading");
    REQUIRE(heading != nullptr);
    CHECK(lv_obj_is_hidden(heading));

    menu.hide();
    process_lvgl(50);
}
