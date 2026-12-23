// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/ui_text.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "helix/ui/text_metrics.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <string>

#include "../catch_amalgamated.hpp"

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

// Test fixture for text widget tests
class TextTest {
  public:
    TextTest() {
        spdlog::set_level(spdlog::level::debug);

        // Initialize LVGL (safe version avoids "already initialized" warnings)
        lv_init_safe();

        // Create a headless display for testing (800x480 = MEDIUM screen)
        alignas(64) static lv_color_t buf[800 * 10];
        display_ = lv_display_create(800, 480);
        lv_display_set_buffers(display_, buf, nullptr, sizeof(buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
        lv_display_set_flush_cb(
            display_, [](lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
                LV_UNUSED(area);
                LV_UNUSED(px_map);
                lv_display_flush_ready(disp); // Dummy flush for headless testing
            });

        // Create a screen to hold test objects
        screen_ = lv_obj_create(nullptr);
        lv_screen_load(screen_);
    }

    ~TextTest() {
        if (screen_) {
            lv_obj_delete(screen_);
            screen_ = nullptr;
        }
        if (display_) {
            lv_display_delete(display_);
            display_ = nullptr;
        }
        spdlog::set_level(spdlog::level::warn);
    }

    lv_obj_t* get_screen() {
        return screen_;
    }

  private:
    lv_display_t* display_ = nullptr;
    lv_obj_t* screen_ = nullptr;
};

// Text Transform Tests

TEST_CASE("text_transform uppercase via event callback", "[ui_text][transform]") {
    TextTest fixture;

    lv_obj_t* label = lv_label_create(fixture.get_screen());

    SECTION("Uppercases ASCII text") {
        lv_label_set_text(label, "Hello World");
        ui_text_apply_transform(label, "uppercase");

        REQUIRE(std::string(lv_label_get_text(label)) == "HELLO WORLD");
    }

    SECTION("Mixed case and numbers") {
        lv_label_set_text(label, "Test 123 mixedCase");
        ui_text_apply_transform(label, "uppercase");

        REQUIRE(std::string(lv_label_get_text(label)) == "TEST 123 MIXEDCASE");
    }

    SECTION("Text set after transform is also uppercased") {
        ui_text_apply_transform(label, "uppercase");
        lv_label_set_text(label, "new text");

        REQUIRE(std::string(lv_label_get_text(label)) == "NEW TEXT");
    }

    SECTION("Accented Latin characters are uppercased") {
        ui_text_apply_transform(label, "uppercase");
        lv_label_set_text(label, "caf\xC3\xA9 na\xC3\xAFve"); // café naïve

        REQUIRE(std::string(lv_label_get_text(label)) == "CAF\xC3\x89 NA\xC3\x8FVE"); // CAFÉ NAÏVE
    }

    SECTION("Cyrillic, Greek and Latin Extended letters are uppercased") {
        ui_text_apply_transform(label, "uppercase");
        const auto upper = [&](const char* text) {
            lv_label_set_text(label, text);
            return std::string(lv_label_get_text(label));
        };
        CHECK(upper("Дисплей") == "ДИСПЛЕЙ");
        CHECK(upper("ёж ѓ") == "ЁЖ Ѓ");
        CHECK(upper("ґ і ї") == "Ґ І Ї");
        CHECK(upper("ελληνικά ς") == "ΕΛΛΗΝΙΚΆ Σ");
        CHECK(upper("łódź őz ÿ") == "ŁÓDŹ ŐZ Ÿ");
        CHECK(upper("tiếng việt") == "TIẾNG VIỆT");
    }

    SECTION("A letter whose uppercase is longer, or has none, is left alone") {
        ui_text_apply_transform(label, "uppercase");
        lv_label_set_text(label, "Größe 中文 ı");
        CHECK(std::string(lv_label_get_text(label)) == "GRÖßE 中文 ı");
    }

    SECTION("A sequence cut off at the end of the text is not read past") {
        ui_text_apply_transform(label, "uppercase");
        lv_label_set_text(label, "ab\xD0");
        CHECK(std::string(lv_label_get_text(label)) == "AB\xD0");
        lv_label_set_text(label, "ab\xE1\xBA");
        CHECK(std::string(lv_label_get_text(label)) == "AB\xE1\xBA");
    }

    lv_obj_delete(label);
}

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
