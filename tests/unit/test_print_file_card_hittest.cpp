// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: builds the shipped ui_xml/components/print_file_card.xml through
//                 XMLTestFixture::create_component() and hit-tests the real widget tree
//                 with lv_indev_search_obj(). ../test_fixtures.h pulls in
//                 include/printer_state.h, include/moonraker_api.h, include/theme_manager.h.
// card_root owns the CLICKED/LONG_PRESSED handlers (ui_print_select_card_view.cpp), so no
// decorative child may absorb a press. #1101

#include "../test_fixtures.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

// Centre point of a widget in absolute screen coords.
lv_point_t centre_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return lv_point_t{(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
}

std::string name_of(lv_obj_t* obj) {
    if (obj == nullptr)
        return "<null>";
    const char* n = lv_obj_get_name(obj);
    return n != nullptr ? n : "<unnamed>";
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "print_file_card: the whole face takes taps and the metadata shows",
                 "[xml][print_file_card][hittest][layout][1208]") {
    REQUIRE(register_component("print_file_card"));
    const char* attrs[] = {
        "filename", "some_long_model_name.gcode", "print_time", "1h 20m", "filament_weight", "24g",
        nullptr};
    lv_obj_t* card = create_component("print_file_card", attrs);
    REQUIRE(card != nullptr);
    lv_obj_update_layout(card);

    lv_obj_t* overlay = lv_obj_find_by_name(card, "metadata_overlay");
    lv_obj_t* filename = lv_obj_find_by_name(card, "filename_label");
    lv_obj_t* row = lv_obj_find_by_name(card, "metadata_row");
    lv_obj_t* time_label = lv_obj_find_by_name(card, "time_label");
    lv_obj_t* filament_label = lv_obj_find_by_name(card, "filament_label");
    REQUIRE(overlay != nullptr);
    REQUIRE(filename != nullptr);
    REQUIRE(row != nullptr);
    REQUIRE(time_label != nullptr);
    REQUIRE(filament_label != nullptr);

    lv_area_t card_area;
    lv_obj_get_coords(card, &card_area);
    // Above the overlay, then the overlay and its decorative children.
    lv_point_t taps[] = {{(card_area.x1 + card_area.x2) / 2, card_area.y1 + 10},
                         centre_of(filename),
                         centre_of(row),
                         centre_of(overlay)};
    for (lv_point_t& tap : taps) {
        lv_obj_t* got = lv_indev_search_obj(test_screen(), &tap);
        INFO("tap at " << tap.x << "," << tap.y << " resolved to " << name_of(got));
        CHECK(got == card);
    }

    // Percentage sizes inside a content-sized row settle at zero height, and the labels then
    // lay out past the bottom of the card.
    CHECK(lv_obj_get_height(row) >= lv_obj_get_height(time_label));
    for (lv_obj_t* label : {time_label, filament_label}) {
        lv_area_t area;
        lv_obj_get_coords(label, &area);
        CHECK(lv_obj_get_height(label) > 0);
        CHECK(area.y2 <= card_area.y2);
    }
}
