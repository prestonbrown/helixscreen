// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_text.cpp
 * @brief Semantic text widgets: stroke and uppercase transform.
 */

#include "../../include/ui_text.h"
#include "../ui_test_utils.h"

#include <spdlog/spdlog.h>

#include <string>

#include "../catch_amalgamated.hpp"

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

TEST_CASE("ui_text_set_stroke stores width, color and opacity; width 0 clears it",
          "[ui_text][stroke]") {
    TextTest fixture;
    ui_text_set_stroke(nullptr, 2, lv_color_black(), LV_OPA_COVER); // no label: no crash

    // Any lv_label takes it, not only the text_* widgets.
    lv_obj_t* label = lv_label_create(fixture.get_screen());
    const lv_color_t red = lv_color_hex(0xFF0000);
    ui_text_set_stroke(label, 2, red, LV_OPA_50);
    CHECK(lv_obj_get_style_text_outline_stroke_width(label, LV_PART_MAIN) == 2);
    CHECK(lv_color_eq(lv_obj_get_style_text_outline_stroke_color(label, LV_PART_MAIN), red));
    CHECK(lv_obj_get_style_text_outline_stroke_opa(label, LV_PART_MAIN) == LV_OPA_50);

    ui_text_set_stroke(label, 0, red, LV_OPA_50);
    CHECK(lv_obj_get_style_text_outline_stroke_width(label, LV_PART_MAIN) == 0);

    lv_obj_delete(label);
}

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
