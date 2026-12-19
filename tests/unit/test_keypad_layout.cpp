// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The numeric keypad's digit order follows the Number Pad Layout setting. Phone
// puts 1-2-3 on top and backspace bottom-left, and on an integer-only field the
// cell the dot would occupy holds a confirm key. Calculator is 7-8-9 on top, dot
// bottom-left, and never shows the in-pad confirm. A field whose range allows a
// negative value adds a +/- key beside the display.

#include "ui_component_keypad.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "input_settings_manager.h"
#include "input_settings_test_helpers.h"
#include "settings_manager.h"

#include <array>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::InputSettingsManager;
using helix::KeypadLayout;

namespace {

struct KeypadLayoutFixture : LVGLUITestFixture {
    float confirmed_ = -1.0f;
    int confirms_ = 0;

    KeypadLayoutFixture() {
        SettingsManager::instance().init_subjects();
        helix_test::reset_input_settings_to_defaults();
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        ui_keypad_init(lv_screen_active());
    }

    ~KeypadLayoutFixture() override {
        NavigationManager::instance().shutdown();
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        helix_test::reset_input_settings_to_defaults();
    }

    lv_obj_t* show(bool allow_decimal, bool allow_negative = false, float min_value = 0,
                   float max_value = 300, const char* title = nullptr,
                   std::optional<float> default_value = std::nullopt) {
        ui_keypad_config_t config = {};
        config.default_value = default_value;
        config.title_label = title;
        config.min_value = min_value;
        config.max_value = max_value;
        config.allow_decimal = allow_decimal;
        config.allow_negative = allow_negative;
        config.callback = [](float value, void* ud) {
            auto* self = static_cast<KeypadLayoutFixture*>(ud);
            self->confirmed_ = value;
            ++self->confirms_;
        };
        config.user_data = this;
        ui_keypad_show(&config);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_t* keypad = lv_obj_find_by_name(lv_screen_active(), "keypad_panel");
        REQUIRE(keypad != nullptr);
        lv_obj_update_layout(keypad);
        return keypad;
    }

    static lv_obj_t* key(lv_obj_t* keypad, const char* name) {
        lv_obj_t* k = lv_obj_find_by_name(keypad, name);
        REQUIRE(k != nullptr);
        return k;
    }

    static int32_t y_of(lv_obj_t* keypad, const char* name) {
        lv_area_t a;
        lv_obj_get_coords(key(keypad, name), &a);
        return a.y1;
    }

    static int32_t x_of(lv_obj_t* keypad, const char* name) {
        lv_area_t a;
        lv_obj_get_coords(key(keypad, name), &a);
        return a.x1;
    }

    static int32_t height_of(lv_obj_t* keypad, const char* name) {
        return lv_obj_get_height(key(keypad, name));
    }

    static bool shown(lv_obj_t* keypad, const char* name) {
        return !lv_obj_is_hidden(key(keypad, name));
    }

    void press(lv_obj_t* keypad, const char* name) {
        lv_obj_send_event(key(keypad, name), LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    static std::string display() {
        return lv_subject_get_string(ui_keypad_get_display_subject());
    }
};

} // namespace

TEST_CASE_METHOD(KeypadLayoutFixture, "Keypad layout defaults to phone",
                 "[keypad][keypad_layout][input_settings]") {
    CHECK(InputSettingsManager::instance().get_keypad_layout() == KeypadLayout::PHONE);
}

TEST_CASE_METHOD(KeypadLayoutFixture, "Phone layout: 1-2-3 on top, backspace bottom-left",
                 "[keypad][keypad_layout]") {
    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::PHONE);
    lv_obj_t* keypad = show(true);

    CHECK(y_of(keypad, "btn_1") < y_of(keypad, "btn_4"));
    CHECK(y_of(keypad, "btn_4") < y_of(keypad, "btn_7"));
    CHECK(y_of(keypad, "btn_7") < y_of(keypad, "btn_0"));
    CHECK(x_of(keypad, "btn_backspace") < x_of(keypad, "btn_0"));
    CHECK(x_of(keypad, "btn_0") < x_of(keypad, "btn_dot"));
    // Every row is the same height, the bottom one included.
    CHECK(height_of(keypad, "btn_1") == height_of(keypad, "btn_0"));
}

TEST_CASE_METHOD(KeypadLayoutFixture, "Calculator layout: 7-8-9 on top, dot bottom-left",
                 "[keypad][keypad_layout]") {
    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::CALCULATOR);
    lv_obj_t* keypad = show(true);

    CHECK(y_of(keypad, "btn_7") < y_of(keypad, "btn_4"));
    CHECK(y_of(keypad, "btn_4") < y_of(keypad, "btn_1"));
    CHECK(y_of(keypad, "btn_1") < y_of(keypad, "btn_0"));
    CHECK(x_of(keypad, "btn_dot") < x_of(keypad, "btn_0"));
    CHECK(x_of(keypad, "btn_0") < x_of(keypad, "btn_backspace"));
    CHECK(height_of(keypad, "btn_7") == height_of(keypad, "btn_0"));
}

TEST_CASE_METHOD(KeypadLayoutFixture, "The in-pad confirm key takes the dot's free cell",
                 "[keypad][keypad_layout]") {
    SECTION("phone, integer field: confirm shown in place of the dot") {
        InputSettingsManager::instance().set_keypad_layout(KeypadLayout::PHONE);
        lv_obj_t* keypad = show(false);
        CHECK(shown(keypad, "btn_confirm"));
        CHECK_FALSE(shown(keypad, "btn_dot"));
    }
    SECTION("phone, decimal field: the dot keeps its cell") {
        InputSettingsManager::instance().set_keypad_layout(KeypadLayout::PHONE);
        lv_obj_t* keypad = show(true);
        CHECK_FALSE(shown(keypad, "btn_confirm"));
        CHECK(shown(keypad, "btn_dot"));
    }
    SECTION("calculator, integer field: the cell stays blank") {
        InputSettingsManager::instance().set_keypad_layout(KeypadLayout::CALCULATOR);
        lv_obj_t* keypad = show(false);
        CHECK_FALSE(shown(keypad, "btn_confirm"));
        CHECK_FALSE(shown(keypad, "btn_dot"));
    }
}

TEST_CASE_METHOD(KeypadLayoutFixture, "The in-pad confirm key confirms the entered value",
                 "[keypad][keypad_layout]") {
    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::PHONE);
    lv_obj_t* keypad = show(false);

    press(keypad, "btn_2");
    press(keypad, "btn_1");
    press(keypad, "btn_0");
    press(keypad, "btn_confirm");

    CHECK(confirms_ == 1);
    CHECK(confirmed_ == 210.0f);
    CHECK_FALSE(ui_keypad_is_visible());
}

TEST_CASE_METHOD(KeypadLayoutFixture, "Changing the setting re-lays out an already built keypad",
                 "[keypad][keypad_layout]") {
    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::PHONE);
    lv_obj_t* keypad = show(false);
    REQUIRE(y_of(keypad, "btn_1") < y_of(keypad, "btn_7"));
    ui_keypad_hide();
    helix::ui::UpdateQueue::instance().drain();

    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::CALCULATOR);
    REQUIRE(show(false) == keypad);

    CHECK(y_of(keypad, "btn_7") < y_of(keypad, "btn_1"));
    CHECK(x_of(keypad, "btn_0") < x_of(keypad, "btn_backspace"));
    CHECK_FALSE(shown(keypad, "btn_confirm"));
}

TEST_CASE_METHOD(KeypadLayoutFixture, "The +/- key appears only on a field that allows negatives",
                 "[keypad][keypad_layout]") {
    lv_obj_t* keypad = show(true);
    CHECK_FALSE(shown(keypad, "btn_sign"));
    ui_keypad_hide();
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(show(true, true, -5) == keypad);
    CHECK(shown(keypad, "btn_sign"));
    // The key sits in front of the display, its top and bottom edges on the display's border.
    CHECK(y_of(keypad, "btn_sign") == y_of(keypad, "input_display"));
    CHECK(height_of(keypad, "btn_sign") == height_of(keypad, "input_display"));
    CHECK(x_of(keypad, "btn_sign") < x_of(keypad, "input_display"));
    ui_keypad_hide();
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(show(false) == keypad);
    CHECK_FALSE(shown(keypad, "btn_sign"));
}

TEST_CASE_METHOD(KeypadLayoutFixture, "The +/- key signs the draft and the range still applies",
                 "[keypad][keypad_layout]") {
    lv_obj_t* keypad = show(true, true, -5, 200);

    press(keypad, "btn_sign");
    CHECK(display() == "-");
    press(keypad, "btn_sign");
    CHECK(display() == "");

    press(keypad, "btn_1");
    press(keypad, "btn_0");
    press(keypad, "btn_sign");
    CHECK(display() == "-10");
    // Below the minimum: refused, and the keypad stays open.
    press(keypad, "btn_set");
    CHECK(confirms_ == 0);
    CHECK(ui_keypad_is_visible());

    press(keypad, "btn_backspace");
    press(keypad, "btn_dot");
    press(keypad, "btn_5");
    CHECK(display() == "-1.5");
    press(keypad, "btn_set");
    CHECK(confirms_ == 1);
    CHECK(confirmed_ == -1.5f);
}

TEST_CASE_METHOD(KeypadLayoutFixture,
                 "A field reaching further below zero than above takes its minimum's digits",
                 "[keypad][keypad_layout]") {
    lv_obj_t* keypad = show(false, true, -100, 5);
    press(keypad, "btn_sign");
    press(keypad, "btn_1");
    press(keypad, "btn_0");
    press(keypad, "btn_0");
    CHECK(display() == "-100");
    press(keypad, "btn_set");
    CHECK(confirmed_ == -100.0f);
}

TEST_CASE_METHOD(KeypadLayoutFixture, "The field name sits in the header between back and Set",
                 "[keypad][keypad_layout]") {
    lv_obj_t* keypad = show(true, false, 0, 300, "Square Corner Velocity");
    lv_obj_t* title = key(keypad, "header_title");
    // As given, not capitalized like a screen title.
    CHECK(std::string(lv_label_get_text(title)) == "Square Corner Velocity");

    lv_area_t header, name, set;
    lv_obj_get_coords(key(keypad, "overlay_header"), &header);
    lv_obj_get_coords(title, &name);
    lv_obj_get_coords(key(keypad, "btn_set"), &set);
    CHECK(name.y1 >= header.y1);
    CHECK(name.y2 <= header.y2);
    CHECK(name.x2 < set.x1);
    CHECK(set.y1 >= header.y1);
    CHECK(set.y2 <= header.y2);
    // Wraps to two lines at most, then dots.
    CHECK(lv_label_get_long_mode(title) == LV_LABEL_LONG_MODE_DOTS);
    const lv_font_t* font = lv_obj_get_style_text_font(title, LV_PART_MAIN);
    CHECK(lv_obj_get_height(title) <= 2 * lv_font_get_line_height(font));
}

TEST_CASE_METHOD(KeypadLayoutFixture,
                 "The reset key appears only on a field with a default, and types it",
                 "[keypad][keypad_layout]") {
    lv_obj_t* keypad = show(false);
    CHECK_FALSE(shown(keypad, "btn_default"));
    ui_keypad_hide();
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(show(false, false, 1, 500, nullptr, 25.0f) == keypad);
    REQUIRE(shown(keypad, "btn_default"));
    // In front of the display, its top and bottom edges on the display's border.
    CHECK(y_of(keypad, "btn_default") == y_of(keypad, "input_display"));
    CHECK(height_of(keypad, "btn_default") == height_of(keypad, "input_display"));
    CHECK(x_of(keypad, "btn_default") < x_of(keypad, "input_display"));

    press(keypad, "btn_4");
    press(keypad, "btn_default");
    CHECK(display() == "25");
    press(keypad, "btn_set");
    CHECK(confirms_ == 1);
    CHECK(confirmed_ == 25.0f);

    SECTION("a fractional default types its decimals") {
        REQUIRE(show(true, false, 0, 10, nullptr, 0.85f) == keypad);
        press(keypad, "btn_default");
        CHECK(display() == "0.85");
    }
    SECTION("a default outside the field's range has no reset key") {
        REQUIRE(show(false, false, 1, 10, nullptr, 25.0f) == keypad);
        CHECK_FALSE(shown(keypad, "btn_default"));
    }
    SECTION("a default the keys cannot type leaves the draft alone") {
        REQUIRE(show(false, false, 1, 500, nullptr, 2.5f) == keypad);
        press(keypad, "btn_4");
        press(keypad, "btn_default");
        CHECK(display() == "4");
    }
}

TEST_CASE_METHOD(KeypadLayoutFixture, "A preset button sets its value and confirms it",
                 "[keypad][keypad_layout]") {
    ui_keypad_config_t config = {};
    config.min_value = 0;
    config.max_value = 100000;
    config.unit_label = "g";
    config.presets = {250.0f, 500.0f, 750.0f, 1000.0f};
    config.callback = [](float value, void* ud) {
        auto* self = static_cast<KeypadLayoutFixture*>(ud);
        self->confirmed_ = value;
        ++self->confirms_;
    };
    config.user_data = this;
    ui_keypad_show(&config);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* keypad = lv_obj_find_by_name(lv_screen_active(), "keypad_panel");
    REQUIRE(keypad != nullptr);
    lv_obj_t* row = key(keypad, "keypad_presets");
    REQUIRE(shown(keypad, "keypad_presets"));
    REQUIRE(lv_obj_get_child_count(row) == 4);
    // The presets share the row evenly and fill it.
    lv_obj_update_layout(row);
    const int w0 = lv_obj_get_width(lv_obj_get_child(row, 0));
    int total = 0;
    int widest_gap = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        const int w = lv_obj_get_width(lv_obj_get_child(row, i));
        widest_gap = std::max(widest_gap, std::abs(w - w0));
        total += w;
    }
    CHECK(widest_gap <= 1);
    CHECK(total >= lv_obj_get_content_width(row) - 3 * 16);

    lv_obj_send_event(lv_obj_get_child(row, 2), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(confirms_ == 1);
    CHECK(confirmed_ == 750.0f);
    CHECK_FALSE(ui_keypad_is_visible());

    // A field with no presets shows no row.
    lv_obj_t* plain = show(false);
    CHECK_FALSE(shown(plain, "keypad_presets"));
}
