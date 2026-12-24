// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"
#include "ui_print_select_list_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "display_format.h"
#include "display_settings_manager.h"
#include "lvgl/src/display/lv_display_private.h" // inv_areas
#include "lvgl/src/misc/lv_area_private.h"       // lv_area_is_in
#include "print_file_data.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::display_format::format_modified_date;
using namespace helix;

namespace {

std::vector<PrintFileData> make_files(const std::string& print_time) {
    std::vector<PrintFileData> files;
    for (int i = 0; i < 3; i++) {
        PrintFileData f{};
        f.filename = "part" + std::to_string(i) + ".gcode";
        f.print_time_str = print_time;
        files.push_back(f);
    }
    return files;
}

std::string visible_print_times(lv_obj_t* container) {
    std::string out;
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); i++) {
        lv_obj_t* row = lv_obj_get_child(container, i);
        if (lv_obj_is_hidden(row)) {
            continue;
        }
        if (lv_obj_t* t = lv_obj_find_by_name(row, "row_print_time")) {
            out += std::string(lv_label_get_text(t)) + ";";
        }
    }
    return out;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrintSelectListView - repopulating the same indices shows the new data",
                 "[print_select_list_view][ui_integration]") {
    PrintSelectListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 600, 400);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container, nullptr, nullptr);

    view.populate(make_files("1h 10m"), false);
    process_lvgl(50);
    REQUIRE(visible_print_times(container) == "1h 10m;1h 10m;1h 10m;");

    // Same count, same indices: only the row contents differ.
    view.populate(make_files("2h 20m"), false);
    process_lvgl(50);
    REQUIRE(visible_print_times(container) == "2h 20m;2h 20m;2h 20m;");
}

TEST_CASE_METHOD(LVGLUITestFixture, "PrintSelectListView - a tapped row reports its file",
                 "[print_select_list_view][ui_integration]") {
    PrintSelectListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 600, 400);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    std::vector<size_t> tapped;
    view.setup(container, [&](size_t index) { tapped.push_back(index); }, nullptr);
    view.populate(make_files("1h 10m"), false);
    process_lvgl(50);

    int row_number = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); i++) {
        lv_obj_t* row = lv_obj_get_child(container, i);
        if (!lv_obj_is_hidden(row) && lv_obj_find_by_name(row, "row_print_time") &&
            ++row_number == 2) {
            lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        }
    }
    CHECK(tapped == std::vector<size_t>{1});
}

// Listing entries are built off the main thread and carry no date text: the row
// formats modified_timestamp in the time format live when it is drawn.
TEST_CASE_METHOD(LVGLUITestFixture, "PrintSelectListView - a row's date follows the time format",
                 "[print_select_list_view][ui_integration]") {
    auto& display = helix::DisplaySettingsManager::instance();
    const helix::TimeFormat saved_format = display.get_time_format();
    PrintSelectListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 600, 400);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container, nullptr, nullptr);
    auto files = make_files("1h");
    files[0].modified_timestamp = 1733063400;
    auto row_date = [&]() {
        return std::string(lv_label_get_text(lv_obj_find_by_name(container, "row_modified")));
    };

    display.set_time_format(helix::TimeFormat::HOUR_12);
    view.populate(files, false);
    const std::string twelve_hour = row_date();
    display.set_time_format(helix::TimeFormat::HOUR_24);
    view.refresh_content(files);
    const std::string twenty_four_hour = row_date();
    const std::string expected = format_modified_date(1733063400);
    display.set_time_format(saved_format);

    CHECK(twelve_hour != twenty_four_hour);
    CHECK(twenty_four_hour == expected);
}

// TEST_MIRROR_OK: builds the shipped ui_xml/components/print_file_card.xml through
//                 XMLTestFixture::create_component() and hit-tests the real widget tree
//                 with lv_indev_search_obj(). ../test_fixtures.h pulls in
//                 include/printer_state.h, include/moonraker_api.h, include/theme_manager.h.
// card_root owns the CLICKED/LONG_PRESSED handlers (ui_print_select_card_view.cpp), so no
// decorative child may absorb a press. #1101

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
