// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"

#include "../test_fixtures.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

lv_obj_t* source_selector(lv_obj_t* panel_root) {
    lv_obj_t* w = lv_obj_find_by_name(panel_root, "source_selector");
    REQUIRE(w != nullptr);
    return w;
}

bool is_hidden(lv_obj_t* w) {
    return lv_obj_is_hidden(w);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "print_select_panel's source_selector visibility follows the "
                 "usb_present / moonraker_access binding",
                 "[ui_integration][print_select][usb]") {
    REQUIRE(register_component("print_select_panel"));

    PrintSelectPanel panel(state(), &api());
    panel.init_subjects(); // registers print_source_usb_present et al. before XML creation

    lv_obj_t* panel_obj = create_component("print_select_panel");
    REQUIRE(panel_obj != nullptr);

    panel.setup(panel_obj, test_screen());
    lv_obj_update_layout(test_screen());
    process_lvgl(20);

    lv_obj_t* selector = source_selector(panel_obj);

    // The Moonraker-access subject is process-wide, so it is set here rather than assumed.
    // The selector shows for a drive that Moonraker cannot already reach by symlink.
    lv_subject_t* access_subject = lv_xml_get_subject(nullptr, "print_source_moonraker_usb_access");
    REQUIRE(access_subject != nullptr);
    lv_subject_set_int(access_subject, 0);

    auto hidden_after = [&] {
        process_lvgl(5);
        return is_hidden(selector);
    };
    panel.on_usb_drive_removed();
    CHECK(hidden_after());
    panel.on_usb_drive_inserted();
    CHECK_FALSE(hidden_after());
    lv_subject_set_int(access_subject, 1);
    CHECK(hidden_after());
    lv_subject_set_int(access_subject, 0);
    CHECK_FALSE(hidden_after());
    panel.on_usb_drive_removed();
    CHECK(hidden_after());
}

TEST_CASE_METHOD(XMLTestFixture,
                 "print_select_panel shows the empty state in place of both views while no file "
                 "is listed",
                 "[ui_integration][print_select]") {
    REQUIRE(register_component("print_select_panel"));
    PrintSelectPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj = create_component("print_select_panel");
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    auto hidden = [&](const char* name) {
        lv_obj_t* w = lv_obj_find_by_name(panel_obj, name);
        REQUIRE(w != nullptr);
        return is_hidden(w);
    };
    for (int view = 0; view < 2; ++view) { // list view, then back to cards
        panel.toggle_view();
        CHECK_FALSE(hidden("empty_state_container"));
        CHECK(hidden("card_view_container"));
        CHECK(hidden("list_view_container"));
    }
}
