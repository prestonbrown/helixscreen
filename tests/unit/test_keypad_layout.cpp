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
#include "keypad_input.h"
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

TEST_CASE_METHOD(KeypadLayoutFixture, "the digit order and corner key follow the layout setting",
                 "[keypad][keypad_layout]") {
    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::PHONE);
    lv_obj_t* keypad = show(false);
    CHECK(y_of(keypad, "btn_1") < y_of(keypad, "btn_4"));
    CHECK(y_of(keypad, "btn_4") < y_of(keypad, "btn_7"));
    CHECK(y_of(keypad, "btn_7") < y_of(keypad, "btn_0"));
    CHECK(x_of(keypad, "btn_backspace") < x_of(keypad, "btn_0"));
    CHECK(height_of(keypad, "btn_1") == height_of(keypad, "btn_0"));
    // An integer field has a confirm key where the dot would be.
    CHECK(shown(keypad, "btn_confirm"));
    CHECK_FALSE(shown(keypad, "btn_dot"));
    ui_keypad_hide();
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(show(true) == keypad);
    CHECK_FALSE(shown(keypad, "btn_confirm"));
    CHECK(shown(keypad, "btn_dot"));
    CHECK(x_of(keypad, "btn_0") < x_of(keypad, "btn_dot"));
    ui_keypad_hide();
    helix::ui::UpdateQueue::instance().drain();

    // Changing the setting re-lays out the keypad already built.
    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::CALCULATOR);
    REQUIRE(show(true) == keypad);
    CHECK(y_of(keypad, "btn_7") < y_of(keypad, "btn_4"));
    CHECK(y_of(keypad, "btn_4") < y_of(keypad, "btn_1"));
    CHECK(y_of(keypad, "btn_1") < y_of(keypad, "btn_0"));
    CHECK(x_of(keypad, "btn_dot") < x_of(keypad, "btn_0"));
    CHECK(x_of(keypad, "btn_0") < x_of(keypad, "btn_backspace"));
    CHECK(height_of(keypad, "btn_7") == height_of(keypad, "btn_0"));
    ui_keypad_hide();
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(show(false) == keypad); // calculator leaves the cell blank
    CHECK_FALSE(shown(keypad, "btn_confirm"));
    CHECK_FALSE(shown(keypad, "btn_dot"));
}

TEST_CASE_METHOD(KeypadLayoutFixture, "typing on the pad signs, range-checks and confirms",
                 "[keypad][keypad_layout]") {
    InputSettingsManager::instance().set_keypad_layout(KeypadLayout::PHONE);
    lv_obj_t* keypad = show(true, true, -5, 200);
    press(keypad, "btn_sign");
    CHECK(display() == "-");
    press(keypad, "btn_sign");
    CHECK(display() == "");
    press(keypad, "btn_1");
    press(keypad, "btn_0");
    press(keypad, "btn_sign");
    CHECK(display() == "-10");
    press(keypad, "btn_set"); // below the minimum: refused, and the keypad stays open
    CHECK(confirms_ == 0);
    CHECK(ui_keypad_is_visible());
    press(keypad, "btn_backspace");
    press(keypad, "btn_dot");
    press(keypad, "btn_5");
    CHECK(display() == "-1.5");
    press(keypad, "btn_set");
    CHECK(confirms_ == 1);
    CHECK(confirmed_ == -1.5f);

    // A range reaching further below zero than above takes its minimum's digits.
    REQUIRE(show(false, true, -100, 5) == keypad);
    press(keypad, "btn_sign");
    press(keypad, "btn_1");
    press(keypad, "btn_0");
    press(keypad, "btn_0");
    CHECK(display() == "-100");
    press(keypad, "btn_set");
    CHECK(confirmed_ == -100.0f);

    REQUIRE(show(false) == keypad);
    press(keypad, "btn_2");
    press(keypad, "btn_1");
    press(keypad, "btn_0");
    press(keypad, "btn_confirm");
    CHECK(confirms_ == 3);
    CHECK(confirmed_ == 210.0f);
    CHECK_FALSE(ui_keypad_is_visible());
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
    lv_obj_send_event(lv_obj_get_child(row, 2), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(confirms_ == 1);
    CHECK(confirmed_ == 750.0f);
    CHECK_FALSE(ui_keypad_is_visible());

    // A field with no presets shows no row.
    lv_obj_t* plain = show(false);
    CHECK_FALSE(shown(plain, "keypad_presets"));
}

using helix::ui::KeypadInput;

namespace {

/// Presses each key of @p keys ('.' dot, '-' sign, '<' backspace, anything else a digit counted
/// from '0') and returns the keys that were refused.
std::string press(KeypadInput& kp, const char* keys) {
    std::string refused;
    for (const char* k = keys; *k; ++k) {
        const bool ok = *k == '.'   ? kp.append_dot()
                        : *k == '-' ? kp.toggle_sign()
                        : *k == '<' ? kp.backspace()
                                    : kp.append_digit(*k - '0');
        if (!ok)
            refused += *k;
    }
    return refused;
}

} // namespace

TEST_CASE("KeypadInput refuses a sign the buffer cannot hold", "[keypad]") {
    KeypadInput kp;
    kp.allow_sign = true;
    kp.max_int_digits = static_cast<int>(KeypadInput::BUF_SIZE) - 1;
    for (size_t i = 0; i < KeypadInput::BUF_SIZE - 1; ++i)
        REQUIRE(kp.append_digit(9));
    CHECK_FALSE(kp.toggle_sign());
    CHECK(kp.buf[0] == '9');
}

TEST_CASE("KeypadInput Ipv4 mode types a dotted quad", "[keypad][ipv4]") {
    struct Row {
        const char* keys;
        const char* refused;
        const char* text;
    };
    // Every row allows the sign, which an address still refuses.
    const Row rows[] = {
        {"192.168.1.50.-", ".-", "192.168.1.50"}, // a fourth point
        {"0011", "1", "001"},                     // three digits an octet
        {".10..", "..", "10."},                   // a point needs an octet before it
        {"2565.260", "60", "255.26"},             // an octet stops at 255
        {"10.0.<<<00", "0", "100"},               // backspace resumes the octet before the point
    };
    for (const Row& row : rows) {
        INFO(row.keys);
        KeypadInput kp;
        kp.mode = KeypadInput::Mode::Ipv4;
        kp.allow_sign = true;
        CHECK(press(kp, row.keys) == row.refused);
        CHECK(std::string(kp.text()) == row.text);
    }
}
