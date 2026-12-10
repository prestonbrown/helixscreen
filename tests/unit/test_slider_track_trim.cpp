// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A slider's fill starts at its track's end. Side padding on a slider is the
// knob's room past the track's ends: the fill and the knob's travel start
// inside it, so the track must start there too, or a strip of bare track shows
// before the fill. Read from the drawn pixels along the slider's centre line.

#include "ui_panel_controls.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "lvgl/src/core/lv_obj_draw_private.h" // ext draw size: the snapshot's margin

#include <cstdlib>

#include "../catch_amalgamated.hpp"

namespace {

struct CentreLine {
    int track_start = -1; ///< First fully opaque pixel, in slider coordinates
    lv_color_t first;     ///< Its colour
    lv_color_t last;      ///< The last fully opaque pixel's colour
};

/// The slider drawn on its own, read along its centre row.
CentreLine read_centre_line(lv_obj_t* slider) {
    lv_obj_update_layout(lv_obj_get_screen(slider));
    lv_draw_buf_t* snap = lv_snapshot_take(slider, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    const int32_t ext = lv_obj_get_ext_draw_size(slider);
    const uint32_t y = static_cast<uint32_t>(ext + lv_obj_get_height(slider) / 2);
    REQUIRE(y < snap->header.h);
    const uint8_t* row = snap->data + y * snap->header.stride;
    CentreLine out;
    for (uint32_t x = 0; x < snap->header.w; ++x) {
        const uint8_t* px = row + x * 4; // B, G, R, A
        if (px[3] != 0xFF) {
            continue;
        }
        const lv_color_t c = lv_color_make(px[2], px[1], px[0]);
        if (out.track_start < 0) {
            out.track_start = static_cast<int>(x) - ext;
            out.first = c;
        }
        out.last = c;
    }
    lv_draw_buf_destroy(snap);
    return out;
}

bool near(lv_color_t a, lv_color_t b) {
    return std::abs(a.red - b.red) <= 8 && std::abs(a.green - b.green) <= 8 &&
           std::abs(a.blue - b.blue) <= 8;
}

lv_color_t fill_colour(lv_obj_t* slider) {
    return lv_obj_get_style_bg_color(slider, LV_PART_INDICATOR);
}

lv_color_t track_colour(lv_obj_t* slider) {
    return lv_obj_get_style_bg_color(slider, LV_PART_MAIN);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A padded slider's track starts where its fill starts",
                 "[slider][theme]") {
    lv_obj_t* slider = lv_slider_create(test_screen());
    lv_obj_set_pos(slider, 40, 40);
    lv_obj_set_size(slider, 200, 16);
    lv_slider_set_range(slider, 0, 100);
    lv_slider_set_value(slider, 50, LV_ANIM_OFF);
    REQUIRE_FALSE(near(fill_colour(slider), track_colour(slider)));

    for (int32_t pad : {0, 12}) {
        CAPTURE(pad);
        lv_obj_set_style_pad_hor(slider, pad, LV_PART_MAIN);
        const CentreLine line = read_centre_line(slider);
        REQUIRE(line.track_start >= 0);
        CHECK(line.track_start == pad);
        CHECK(near(line.first, fill_colour(slider)));
        CHECK(near(line.last, track_colour(slider)));
    }
    lv_obj_delete(slider);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Controls part fan slider's fill starts at its track's end",
                 "[slider][controls][fan]") {
    ControlsPanel panel(state(), nullptr);
    panel.init_subjects();
    auto* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    lv_obj_t* slider = lv_obj_find_by_name(panel_obj, "part_fan_slider");
    REQUIRE(slider != nullptr);
    lv_slider_set_value(slider, 50, LV_ANIM_OFF);

    const CentreLine line = read_centre_line(slider);
    REQUIRE(line.track_start >= 0);
    CHECK(near(line.first, fill_colour(slider)));
    CHECK(near(line.last, track_colour(slider)));

    lv_obj_delete(panel_obj);
    helix::ui::UpdateQueue::instance().drain();
    panel.deinit_subjects();
    helix::ui::UpdateQueue::instance().drain();
}
