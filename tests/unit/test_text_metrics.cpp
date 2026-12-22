// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "helix/ui/text_metrics.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <string>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture, "fit_dropdown_to_text widens a dropdown to its closed text",
                 "[text_metrics][target_tool]") {
    lv_obj_t* dd = lv_dropdown_create(test_screen());
    lv_dropdown_set_options(dd, "Tool 1 (T0)\nTool 2 (T1)");
    lv_obj_set_style_min_width(dd, 120, LV_PART_MAIN);
    const lv_font_t* font = lv_obj_get_style_text_font(dd, LV_PART_MAIN);

    lv_dropdown_set_text(dd, "1");
    helix::ui::fit_dropdown_to_text(dd);
    lv_obj_update_layout(dd);
    const int32_t narrow = lv_obj_get_width(dd);
    // Short text keeps the XML floor.
    CHECK(narrow == 120);

    lv_dropdown_set_text(dd, "Toolhead Number 1");
    helix::ui::fit_dropdown_to_text(dd);
    lv_obj_update_layout(dd);
    const int32_t wide = lv_obj_get_width(dd);
    // Room for the text and the arrow beside it.
    CHECK(wide > helix::ui::text_width("Toolhead Number 1", font) +
                     lv_font_get_line_height(lv_obj_get_style_text_font(dd, LV_PART_INDICATOR)));

    // Shrinking the text shrinks the control again.
    lv_dropdown_set_text(dd, "1");
    helix::ui::fit_dropdown_to_text(dd);
    lv_obj_update_layout(dd);
    CHECK(lv_obj_get_width(dd) == 120);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the full text shows in exactly its room, the short one in a pixel less",
                 "[text_metrics]") {
    lv_obj_t* box = lv_obj_create(test_screen());
    // The box's content width is the room: no padding and no border, which
    // the active theme otherwise sets (LVGL's default draws a 2 px border).
    lv_obj_set_style_pad_all(box, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 0, LV_PART_MAIN);
    lv_obj_t* full = lv_label_create(box);
    lv_obj_t* fallback = lv_label_create(box);
    lv_label_set_text(full, "205\xC2\xB0"
                            "C / 60\xC2\xB0"
                            "C");
    lv_label_set_text(fallback, "205\xC2\xB0"
                                "C");
    const int32_t needed = helix::ui::text_width(lv_label_get_text(full),
                                                 lv_obj_get_style_text_font(full, LV_PART_MAIN));

    // Exactly the room the text needs: the full form shows.
    lv_obj_set_width(box, needed);
    lv_obj_update_layout(box);
    helix::ui::show_label_that_fits(full, fallback);
    CHECK_FALSE(lv_obj_is_hidden(full));
    CHECK(lv_obj_is_hidden(fallback));

    // One pixel short: the fallback replaces it.
    lv_obj_set_width(box, needed - 1);
    lv_obj_update_layout(box);
    helix::ui::show_label_that_fits(full, fallback);
    CHECK(lv_obj_is_hidden(full));
    CHECK_FALSE(lv_obj_is_hidden(fallback));

    // text_that_fits picks between two strings for one label.
    lv_obj_t* label = lv_label_create(test_screen());
    lv_obj_set_style_pad_all(label, 0, LV_PART_MAIN);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
    const char* long_text = "Load Gate 0";
    const char* short_text = "Gate 0";
    const int32_t label_needed =
        helix::ui::text_width(long_text, lv_obj_get_style_text_font(label, LV_PART_MAIN));

    // Exactly the room the text needs: the full form.
    lv_obj_set_width(label, label_needed);
    lv_obj_update_layout(label);
    CHECK(std::string(helix::ui::text_that_fits(label, long_text, short_text)) == long_text);

    // One pixel short: the short form, which keeps the number.
    lv_obj_set_width(label, label_needed - 1);
    lv_obj_update_layout(label);
    CHECK(std::string(helix::ui::text_that_fits(label, long_text, short_text)) == short_text);

    // Not laid out yet: no room, so the short form until a resize says otherwise.
    lv_obj_t* fresh = lv_label_create(test_screen());
    lv_obj_set_width(fresh, 0);
    CHECK(std::string(helix::ui::text_that_fits(fresh, long_text, short_text)) == short_text);
}

LV_FONT_DECLARE(noto_sans_light_16);
LV_FONT_DECLARE(noto_sans_light_26);

namespace {
/// The middle of what @p obj draws, from its top-left corner: the box of every pixel any glyph
/// covers at all. False when it draws nothing.
bool drawn_middle(lv_obj_t* obj, float& x, float& y) {
    lv_draw_buf_t* snap = lv_snapshot_take(obj, LV_COLOR_FORMAT_ARGB8888);
    if (!snap)
        return false;
    const uint32_t w = snap->header.w;
    const uint32_t h = snap->header.h;
    const uint32_t stride = snap->header.stride ? snap->header.stride : w * 4;
    int32_t x1 = INT32_MAX, y1 = INT32_MAX, x2 = INT32_MIN, y2 = INT32_MIN;
    for (uint32_t r = 0; r < h; ++r) {
        const uint8_t* row = snap->data + r * stride;
        for (uint32_t c = 0; c < w; ++c) {
            if (row[c * 4 + 3] > 0) {
                x1 = std::min<int32_t>(x1, (int32_t)c);
                x2 = std::max<int32_t>(x2, (int32_t)c);
                y1 = std::min<int32_t>(y1, (int32_t)r);
                y2 = std::max<int32_t>(y2, (int32_t)r);
            }
        }
    }
    lv_draw_buf_destroy(snap);
    x = (float)(x1 + x2 + 1) / 2.0f;
    y = (float)(y1 + y2 + 1) / 2.0f;
    return x1 <= x2;
}
} // namespace
