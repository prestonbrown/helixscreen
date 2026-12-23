// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_buffer_status_modal_clog_bar.cpp
 * @brief The Buffer Status modal embeds clog_bar_body, the bar the FlowGuard tile draws.
 */

#include "ui_clog_bar.h"

#include "../lvgl_ui_test_fixture.h"
#include "ams_state.h"
#include "clog_meter_geometry.h"
#include "helix-xml/src/xml/lv_xml.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

void publish(int mode, int value, int danger, int peak) {
    auto& ams = AmsState::instance();
    lv_subject_set_int(ams.get_clog_meter_mode_subject(), mode);
    lv_subject_set_int(ams.get_clog_meter_value_subject(), value);
    lv_subject_set_int(ams.get_clog_meter_danger_pct_subject(), danger);
    lv_subject_set_int(ams.get_clog_meter_peak_pct_subject(), peak);
}

/// Build the dialog the way Modal::show does, minus the stack plumbing.
lv_obj_t* build_modal(lv_obj_t* parent) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "buffer_status_modal", nullptr));
}

} // namespace

// The modal is reachable on a printer whose only filament sensor is the buffer, so the bar
// gates on clog_meter_mode, live, and not on the modal being open.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "buffer_status_modal shows the clog bar only with a detection source",
                 "[modals][buffer_status][clog][1017]") {
    AmsState::instance().init_subjects(true);
    publish(static_cast<int>(ui::ClogMeterMode::None), 0, 0, 0);

    lv_obj_t* dialog = build_modal(test_screen());
    REQUIRE(dialog != nullptr);
    lv_obj_t* bar_root = lv_obj_find_by_name(dialog, "clog_bar");
    REQUIRE(bar_root != nullptr); // built, but not shown
    lv_obj_update_layout(dialog);
    CHECK(lv_obj_is_hidden(bar_root));

    publish(static_cast<int>(ui::ClogMeterMode::Flowguard), /*value=*/60, /*danger=*/80,
            /*peak=*/70);
    lv_obj_update_layout(dialog);
    CHECK_FALSE(lv_obj_is_hidden(bar_root));

    // The component resolved and brought its named objects with it.
    lv_obj_t* track = lv_obj_find_by_name(dialog, "clog_bar_track");
    REQUIRE(track != nullptr);
    ui::UiClogBar bar(dialog);
    REQUIRE(bar.is_valid());
    lv_obj_update_layout(dialog);
    bar.relayout();
    const int track_w = lv_obj_get_content_width(track);
    REQUIRE(track_w > 0);
    lv_obj_t* fill = lv_obj_find_by_name(track, "clog_bar_fill");
    REQUIRE(fill != nullptr);
    const auto g =
        ui::clog_bar_geometry(static_cast<int>(ui::ClogMeterMode::Flowguard), 60, 80, 70, track_w);
    // Read off the modal's own track: fails at a width that makes the bar useless too.
    CHECK(lv_obj_get_width(fill) == g.fill_w);
    CHECK(g.fill_w > 0);
}
