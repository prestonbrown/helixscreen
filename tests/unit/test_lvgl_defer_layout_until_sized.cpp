// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: exercises LVGL's textarea and image with
// patches/lvgl_defer_layout_until_sized.patch, no HelixScreen header

/**
 * @file test_lvgl_defer_layout_until_sized.cpp
 * @brief A text area or image that no layout has sized yet forces no layout of the screen.
 *
 * Stock LVGL forces a layout of the whole screen to scroll a new text area's cursor
 * into view, and to scale an inner-aligned image; on a slow printer each forced layout
 * of a big screen costs tens of ms. patches/lvgl_defer_layout_until_sized.patch leaves
 * both to the first layout, and these cases pin what the user sees after it: the cursor
 * in view, the image scaled to fit.
 */

#include "ui_work_counter.h"

#include "../lvgl_test_fixture.h"
#include "lvgl/lvgl.h"

#include <functional>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

constexpr int32_t kBoxW = 120;
constexpr int32_t kBoxH = 60;

class DeferLayoutFixture : public LVGLTestFixture {
  protected:
    DeferLayoutFixture() {
        // A laid-out parent, as when a screen adds a field to a panel already on screen.
        parent_ = lv_obj_create(test_screen());
        lv_obj_set_size(parent_, 400, 300);
        lv_refr_now(lv_display_get_default());
    }

    uint32_t forced_layouts_during(const std::function<void()>& build) {
        lv_display_t* display = lv_display_get_default();
        const auto before = helix::ui::sample_ui_work(display);
        build();
        return helix::ui::ui_work_between(before, helix::ui::sample_ui_work(display))
            .forced_layouts;
    }

    lv_obj_t* make_textarea(bool one_line) {
        lv_obj_t* ta = lv_textarea_create(parent_);
        lv_obj_set_size(ta, kBoxW, one_line ? LV_SIZE_CONTENT : kBoxH);
        lv_textarea_set_one_line(ta, one_line);
        return ta;
    }

    /// A frame (its layout pass included), then the scroll animation to its end.
    void settle() {
        lv_refr_now(lv_display_get_default());
        process_lvgl(1000);
    }

    /// The cursor's letter sits inside the text area's visible content, judged at the
    /// scroll position the text area is at or animating to.
    static bool cursor_in_view(lv_obj_t* ta) {
        lv_obj_t* label = lv_textarea_get_label(ta);
        lv_point_t letter;
        lv_label_get_letter_pos(label, lv_textarea_get_cursor_pos(ta), &letter);
        lv_point_t scroll;
        lv_obj_get_scroll_end(ta, &scroll);
        const lv_font_t* font = lv_obj_get_style_text_font(ta, LV_PART_MAIN);
        const int32_t line_h = lv_font_get_line_height(font);
        UNSCOPED_INFO("letter " << letter.x << "," << letter.y << " scroll " << scroll.x << ","
                                << scroll.y << " content " << lv_obj_get_content_width(ta) << "x"
                                << lv_obj_get_content_height(ta));
        const bool x_in =
            letter.x >= scroll.x && letter.x <= scroll.x + lv_obj_get_content_width(ta);
        const bool y_in =
            letter.y >= scroll.y && letter.y + line_h <= scroll.y + lv_obj_get_content_height(ta);
        return x_in && y_in;
    }

    lv_obj_t* parent_ = nullptr;
};

std::string long_line() {
    return std::string(60, 'w');
}

/// A cursor position on line 6 of many_lines().
constexpr int32_t kMidTextCursor = 45;

std::string many_lines() {
    std::string s;
    for (int i = 0; i < 12; ++i)
        s += "line " + std::to_string(i) + "\n";
    return s + "end";
}

} // namespace

TEST_CASE_METHOD(DeferLayoutFixture, "a text area built and filled forces no layout",
                 "[lvgl][textarea][ui_work]") {
    const uint32_t forced = forced_layouts_during([this] {
        lv_obj_t* one = make_textarea(true);
        lv_textarea_set_text(one, long_line().c_str());
        lv_obj_t* multi = make_textarea(false);
        lv_textarea_set_text(multi, many_lines().c_str());
        // The accepted-characters path adds the text a character at a time.
        lv_obj_t* digits = make_textarea(true);
        lv_textarea_set_accepted_chars(digits, "0123456789");
        lv_textarea_set_text(digits, "1234567890123456789012345678901234567890");
    });
    CHECK(forced == 0);
}

TEST_CASE_METHOD(DeferLayoutFixture,
                 "a one-line text area filled before its first layout shows its cursor",
                 "[lvgl][textarea]") {
    lv_obj_t* ta = make_textarea(true);
    lv_textarea_set_text(ta, long_line().c_str());
    settle();
    REQUIRE(lv_obj_get_scroll_x(ta) > 0);
    CHECK(cursor_in_view(ta));
}

TEST_CASE_METHOD(DeferLayoutFixture,
                 "a multi-line text area filled before its first layout shows its cursor",
                 "[lvgl][textarea]") {
    lv_obj_t* ta = make_textarea(false);
    lv_textarea_set_text(ta, many_lines().c_str());
    // Mid-text, so neither end of the scroll range happens to show it.
    lv_textarea_set_cursor_pos(ta, kMidTextCursor);
    settle();
    REQUIRE(lv_obj_get_scroll_y(ta) > 0);
    CHECK(cursor_in_view(ta));
}

TEST_CASE_METHOD(DeferLayoutFixture,
                 "set_text on a laid-out text area scrolls to the cursor at once",
                 "[lvgl][textarea]") {
    lv_obj_t* ta = make_textarea(true);
    lv_textarea_set_text(ta, "short");
    settle();
    REQUIRE(lv_obj_get_scroll_x(ta) == 0);

    lv_textarea_set_text(ta, long_line().c_str());
    // No frame or layout in between: the scroll is already under way.
    CHECK(cursor_in_view(ta));
    settle();
    CHECK(cursor_in_view(ta));
}

TEST_CASE_METHOD(DeferLayoutFixture, "an inner-aligned image scales to its first size",
                 "[lvgl][image][ui_work]") {
    lv_obj_t* img = nullptr;
    const uint32_t forced = forced_layouts_during([&] {
        img = lv_image_create(parent_);
        lv_image_set_src(img, "A:assets/images/folder.png");
        lv_obj_set_size(img, 200, 100);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
        lv_image_set_pivot(img, 10, 10);
    });
    CHECK(forced == 0);

    lv_image_header_t header;
    REQUIRE(lv_image_decoder_get_info("A:assets/images/folder.png", &header) == LV_RESULT_OK);
    REQUIRE(header.w > 0);
    REQUIRE(header.h > 0);
    settle();
    INFO("image " << header.w << "x" << header.h << " obj " << lv_obj_get_width(img) << "x"
                  << lv_obj_get_height(img));
    CHECK(lv_image_get_scale_x(img) == 200 * LV_SCALE_NONE / static_cast<int32_t>(header.w));
    CHECK(lv_image_get_scale_y(img) == 100 * LV_SCALE_NONE / static_cast<int32_t>(header.h));
}
