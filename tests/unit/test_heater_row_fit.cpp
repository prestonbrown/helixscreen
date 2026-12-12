// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_heater_row_fit.cpp
 * @brief A heater row drops its name, never its reading, where the two cannot
 *        share the line (helix::ui::fit_heater_row).
 */

#include "ui_heater_row_fit.h"
#include "ui_overlay_temp_graph.h"

#include "../test_fixtures.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include "../catch_amalgamated.hpp"

namespace {

/// A bed row at @p width px wide with its heater off, laid out.
lv_obj_t* bed_row(lv_obj_t* parent, int32_t width, const char* label) {
    lv_obj_t* host = lv_obj_create(parent);
    lv_obj_set_size(host, width, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(host, 0, LV_PART_MAIN);
    const char* attrs[] = {"label",      label,         "current", "bed_temp", "target",
                           "bed_target", "status_line", "false",   nullptr};
    auto* row = static_cast<lv_obj_t*>(lv_xml_create(host, "heater_row", attrs));
    REQUIRE(row != nullptr);
    return row;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a heater row keeps its name only where the line holds both",
                 "[heater_row][i18n]") {
    helix::ui::register_heater_row_callbacks();
    lv_subject_set_int(state().temperature_state().get_bed_temp_subject(), 290);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 0);

    lv_obj_t* roomy = bed_row(test_screen(), 400, "A rather long heater name");
    lv_obj_t* tight = bed_row(test_screen(), 180, "A rather long heater name");
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    lv_obj_update_layout(test_screen());

    auto name_shown = [](lv_obj_t* row) {
        lv_obj_t* slot = lv_obj_find_by_name(row, "heater_row_name_slot");
        REQUIRE(slot != nullptr);
        return !lv_obj_is_hidden(slot);
    };
    CHECK(name_shown(roomy));
    CHECK_FALSE(name_shown(tight));

    // The reading stays inside the tight row, whole.
    lv_obj_t* reading = lv_obj_find_by_name(tight, "heater_row_reading");
    REQUIRE(reading != nullptr);
    lv_area_t row_box;
    lv_area_t reading_box;
    lv_obj_get_coords(tight, &row_box);
    lv_obj_get_coords(reading, &reading_box);
    CHECK(reading_box.x1 >= row_box.x1);
    CHECK(reading_box.x2 <= row_box.x2);

    // Widening the tight row brings its name back.
    lv_obj_set_width(lv_obj_get_parent(tight), 400);
    lv_obj_update_layout(test_screen());
    CHECK(name_shown(tight));
}
