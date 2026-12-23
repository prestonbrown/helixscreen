// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// header_bar's two slots: header_content, the strip a screen parks readouts in (the Motion
// panel's X/Y/Z), and actions, its own buttons at the right end. A header that fills neither
// must cost no layout and absorb no taps.

#include "../test_fixtures.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml_component.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

TEST_CASE_METHOD(XMLTestFixture,
                 "overlay_panel puts injected readouts and buttons in the header's slots",
                 "[header_bar][xml][header_actions]") {
    REQUIRE(register_component("header_bar"));
    REQUIRE(lv_xml_register_component_from_data(
                "slot_filler_screen",
                "<component>"
                "<view extends=\"overlay_panel\" title=\"Tune\">"
                "<overlay_panel-header_content>"
                "<lv_label name=\"injected_coord\" text=\"X 0.00\"/>"
                "</overlay_panel-header_content>"
                "<overlay_panel-actions>"
                "<ui_button name=\"btn_first\" height=\"content\" text=\"A\"/>"
                "<ui_button name=\"btn_second\" height=\"content\" text=\"B\"/>"
                "</overlay_panel-actions>"
                "<lv_label name=\"body_label\" text=\"body\"/>"
                "</view>"
                "</component>") == LV_RESULT_OK);

    lv_obj_t* screen = create_component("slot_filler_screen");
    REQUIRE(screen != nullptr);
    UpdateQueue::instance().drain();
    lv_obj_update_layout(screen);

    lv_obj_t* header = lv_obj_find_by_name(screen, "overlay_header");
    REQUIRE(header != nullptr);
    lv_obj_t* strip = lv_obj_find_by_name(header, "header_content");
    lv_obj_t* host = lv_obj_find_by_name(header, "header_actions");
    lv_obj_t* injected = lv_obj_find_by_name(screen, "injected_coord");
    lv_obj_t* first = lv_obj_find_by_name(screen, "btn_first");
    lv_obj_t* second = lv_obj_find_by_name(screen, "btn_second");
    REQUIRE(strip != nullptr);
    REQUIRE(host != nullptr);
    REQUIRE(injected != nullptr);
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    CHECK(lv_obj_get_parent(injected) == strip);
    CHECK(lv_obj_get_parent(first) == host);
    CHECK(lv_obj_get_parent(second) == host);
    CHECK_FALSE(lv_obj_is_hidden(host));
    // Body content still goes to overlay_content, not the header.
    CHECK(lv_obj_get_parent(lv_obj_find_by_name(screen, "body_label")) ==
          lv_obj_find_by_name(screen, "overlay_content"));

    // Title region, readouts, then buttons at the bar's right end.
    lv_obj_t* back = lv_obj_find_by_name(header, "back_button");
    REQUIRE(back != nullptr);
    CHECK(lv_obj_get_index(back) < lv_obj_get_index(strip));
    CHECK(lv_obj_get_index(strip) < lv_obj_get_index(host));

    // Spaced as the bar spaces its own children.
    CHECK(lv_obj_get_style_pad_column(host, LV_PART_MAIN) ==
          lv_obj_get_style_pad_column(header, LV_PART_MAIN));
    lv_area_t a, b;
    lv_obj_get_coords(first, &a);
    lv_obj_get_coords(second, &b);
    CHECK(b.x1 - a.x2 - 1 == lv_obj_get_style_pad_column(header, LV_PART_MAIN));
}
