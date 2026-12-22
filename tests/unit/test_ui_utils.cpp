// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "display_format.h"
#include "system_settings_manager.h"
#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::display_format::format_filament_weight;
using helix::display_format::format_file_size;
using helix::display_format::format_print_time;
using helix::display_format::format_relative_time;
using helix::display_format::format_uptime;

TEST_CASE("UI Utils: format_print_time", "[ui_utils][format]") {
    const struct {
        int minutes;
        const char* text;
    } rows[] = {{0, "0 min"},    {1, "1 min"}, {59, "59 min"}, {60, "1h"},    {90, "1h 30m"},
                {119, "1h 59m"}, {120, "2h"},  {125, "2h 5m"}, {1440, "24h"}, {10000, "166h 40m"}};
    for (const auto& row : rows) {
        CAPTURE(row.minutes);
        CHECK(format_print_time(row.minutes) == row.text);
    }
}

TEST_CASE("UI Utils: format_filament_weight", "[ui_utils][format]") {
    const struct {
        float grams;
        const char* text;
    } rows[] = {{0.0f, "0.0 g"}, {0.5f, "0.5 g"},    {0.99f, "1.0 g"},
                {1.0f, "1.0 g"}, {9.99f, "10.0 g"},  {10.0f, "10 g"},
                {45.7f, "46 g"}, {999.9f, "1000 g"}, {10000.0f, "10000 g"}};
    for (const auto& row : rows) {
        CAPTURE(row.grams);
        CHECK(format_filament_weight(row.grams) == row.text);
    }
}

TEST_CASE("UI Utils: format_file_size", "[ui_utils][format]") {
    const struct {
        size_t bytes;
        const char* text;
    } rows[] = {{0, "0 B"},
                {1023, "1023 B"},
                {1024, "1.0 KB"},
                {1536, "1.5 KB"},
                {1048575, "1024.0 KB"},
                {1048576, "1.0 MB"},
                {52428800, "50.0 MB"},
                {1073741824, "1.00 GB"},
                {2147483648, "2.00 GB"}};
    for (const auto& row : rows) {
        CAPTURE(row.bytes);
        CHECK(format_file_size(row.bytes) == row.text);
    }
}

// format_relative_time() Tests

TEST_CASE("UI Utils: format_relative_time", "[ui_utils][format][i18n]") {
    SECTION("Just now - under 1 minute") {
        REQUIRE(format_relative_time(0) == "Just now");
        REQUIRE(format_relative_time(30000) == "Just now"); // 30s
        REQUIRE(format_relative_time(59999) == "Just now"); // 59.999s
    }

    SECTION("Minutes ago") {
        REQUIRE(format_relative_time(60000) == "1 min ago");    // exactly 1 min
        REQUIRE(format_relative_time(120000) == "2 min ago");   // 2 min
        REQUIRE(format_relative_time(300000) == "5 min ago");   // 5 min
        REQUIRE(format_relative_time(3599999) == "59 min ago"); // just under 1 hour
    }

    SECTION("Hours ago") {
        REQUIRE(format_relative_time(3600000) == "1 hour ago");    // exactly 1 hour
        REQUIRE(format_relative_time(7200000) == "2 hours ago");   // 2 hours
        REQUIRE(format_relative_time(86399999) == "23 hours ago"); // just under 1 day
    }

    SECTION("Days ago") {
        REQUIRE(format_relative_time(86400000) == "1 day ago");   // exactly 1 day
        REQUIRE(format_relative_time(172800000) == "2 days ago"); // 2 days
        REQUIRE(format_relative_time(604800000) == "7 days ago"); // 1 week
    }
}

// format_uptime() Tests

TEST_CASE_METHOD(LVGLTestFixture, "UI Utils: format_uptime", "[ui_utils][format][i18n][1939]") {
    struct RestoreEnglish {
        ~RestoreEnglish() {
            helix::SystemSettingsManager::instance().set_language("en");
        }
    } restore_english;
    helix::SystemSettingsManager::instance().set_language("en");

    SECTION("English") {
        CHECK(format_uptime(-1) == "Up: --");
        CHECK(format_uptime(42 * 60) == "Up: 42m");
        CHECK(format_uptime(3 * 3600 + 12 * 60) == "Up: 3h 12m");
        CHECK(format_uptime(3 * 86400 + 14 * 3600 + 5 * 60) == "Up: 3d 14h");
    }

    SECTION("Translated") {
        helix::SystemSettingsManager::instance().set_language("de");
        CHECK(format_uptime(3 * 3600 + 12 * 60) == "Betriebszeit: 3 Std 12 Min");
        CHECK(format_uptime(3 * 86400 + 14 * 3600) == "Betriebszeit: 3 Tg. 14 Std");
    }
}

TEST_CASE("UI Utils: ui_get_responsive_header_height steps at 400 and 480",
          "[ui_utils][responsive]") {
    const struct {
        int32_t screen, header;
    } rows[] = {{320, 40}, {399, 40}, {400, 48}, {479, 48}, {480, 60}, {1080, 60}};
    for (const auto& row : rows) {
        CAPTURE(row.screen);
        CHECK(ui_get_responsive_header_height(row.screen) == row.header);
    }
}

TEST_CASE("UI Utils: ui_brightness_to_lightbulb_icon bands", "[ui_utils][led]") {
    const struct {
        int first, last;
        const char* icon;
    } rows[] = {
        {-100, 0, "lightbulb_outline"}, {1, 14, "lightbulb_on_10"},  {15, 24, "lightbulb_on_20"},
        {25, 34, "lightbulb_on_30"},    {35, 44, "lightbulb_on_40"}, {45, 54, "lightbulb_on_50"},
        {55, 64, "lightbulb_on_60"},    {65, 74, "lightbulb_on_70"}, {75, 84, "lightbulb_on_80"},
        {85, 94, "lightbulb_on_90"},    {95, 255, "lightbulb_on"}};
    for (const auto& row : rows) {
        CAPTURE(row.icon);
        CHECK(std::string(ui_brightness_to_lightbulb_icon(row.first)) == row.icon);
        CHECK(std::string(ui_brightness_to_lightbulb_icon(row.last)) == row.icon);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "UI Utils: disable_widget_clicks_recursive strips descendants, not the root",
                 "[ui_utils][widget_flags]") {
    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_t* child = lv_obj_create(root);
    lv_obj_t* sibling = lv_obj_create(root);
    lv_obj_t* grandchild = lv_obj_create(child);
    REQUIRE(lv_obj_is_clickable(grandchild)); // LVGL objects are clickable by default

    helix::ui::disable_widget_clicks_recursive(root);

    CHECK(lv_obj_is_clickable(root));
    CHECK_FALSE(lv_obj_is_clickable(child));
    CHECK_FALSE(lv_obj_is_clickable(sibling));
    CHECK_FALSE(lv_obj_is_clickable(grandchild));
}

TEST_CASE_METHOD(LVGLTestFixture, "UI Utils: clear_pressed_state_recursive clears only PRESSED",
                 "[ui_utils][widget_flags]") {
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_t* child = lv_obj_create(parent);
    lv_obj_t* grandchild = lv_obj_create(child);
    for (lv_obj_t* obj : {parent, child, grandchild}) {
        lv_obj_add_state(obj, LV_STATE_PRESSED);
    }
    lv_obj_add_state(grandchild, LV_STATE_CHECKED);

    helix::ui::clear_pressed_state_recursive(parent);

    for (lv_obj_t* obj : {parent, child, grandchild}) {
        CHECK_FALSE(lv_obj_has_state(obj, LV_STATE_PRESSED));
    }
    CHECK(lv_obj_has_state(grandchild, LV_STATE_CHECKED));
}

TEST_CASE_METHOD(LVGLTestFixture, "UI Utils: has_sane_parent_chain refuses only a cycle",
                 "[ui_utils][parent_chain][edge]") {
    CHECK(helix::ui::has_sane_parent_chain(nullptr));
    CHECK(helix::ui::has_sane_parent_chain(test_screen()));
    // 128 is the cap; 100 levels walk cleanly.
    lv_obj_t* deep = test_screen();
    for (int i = 0; i < 100; ++i) {
        deep = lv_obj_create(deep);
    }
    CHECK(helix::ui::has_sane_parent_chain(deep));

    // A parent cycle, as memory reuse after a free produces. LVGL's API cannot make
    // one, so write obj->parent through a mirror of the struct's leading fields.
    lv_obj_t* a = lv_obj_create(test_screen());
    lv_obj_t* b = lv_obj_create(a);
    struct LvObjPublic {
        void* class_p;
        lv_obj_t* parent;
    };
    reinterpret_cast<LvObjPublic*>(a)->parent = b;
    CHECK_FALSE(helix::ui::has_sane_parent_chain(a));
    CHECK_FALSE(helix::ui::has_sane_parent_chain(b));
    // Restore before teardown so LVGL cleanup does not spin.
    reinterpret_cast<LvObjPublic*>(a)->parent = test_screen();
}

// A widget safe_clean_children() has condemned sits on lv_layer_top() until its async
// delete; reading it as off screen is what stops a relayout of it (#1001).
TEST_CASE_METHOD(LVGLTestFixture, "UI Utils: is_on_active_screen", "[ui_utils][active_screen]") {
    lv_obj_t* other_screen = lv_obj_create(nullptr);
    lv_obj_t* nested = lv_obj_create(lv_obj_create(test_screen()));
    const struct {
        const char* name;
        lv_obj_t* obj;
        bool on_screen;
    } rows[] = {{"null", nullptr, false},
                {"nested on the active screen", nested, true},
                {"on layer_top", lv_obj_create(lv_layer_top()), false},
                {"on an inactive screen", lv_obj_create(other_screen), false}};
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::ui::is_on_active_screen(row.obj) == row.on_screen);
    }
    lv_obj_delete(rows[2].obj);
    lv_obj_delete(other_screen);
}

namespace {
int g_layout_passes = 0;
void count_layout_pass(lv_event_t*) {
    ++g_layout_passes;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "UI Utils: safe_clean_children - an empty container runs no layout pass",
                 "[ui_utils][safe_clean]") {
    lv_display_t* disp = lv_obj_get_display(test_screen());
    lv_display_add_event_cb(disp, count_layout_pass, LV_EVENT_UPDATE_LAYOUT_COMPLETED, nullptr);
    lv_obj_t* container = lv_obj_create(test_screen());

    g_layout_passes = 0;
    helix::ui::safe_clean_children(container);
    CHECK(g_layout_passes == 0);

    lv_obj_create(container);
    lv_obj_create(container);
    g_layout_passes = 0;
    helix::ui::safe_clean_children(container);
    CHECK(g_layout_passes >= 1);
    CHECK(lv_obj_get_child_count(container) == 0);

    lv_display_remove_event_cb_with_user_data(disp, count_layout_pass, nullptr);
}

// store_until_deleted()

TEST_CASE_METHOD(LVGLTestFixture,
                 "UI Utils: store_until_deleted ignores the death of an object the slot has left",
                 "[ui_utils][store_until_deleted]") {
    lv_obj_t* slot = nullptr;
    lv_obj_t* a = lv_obj_create(test_screen());
    lv_obj_t* b = lv_obj_create(test_screen());
    helix::ui::store_until_deleted(&slot, a);
    helix::ui::store_until_deleted(&slot, b);

    lv_obj_delete(a);
    CHECK(slot == b);

    lv_obj_delete(b);
    CHECK(slot == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "UI Utils: store_until_deleted adds one handler; nullptr empties the slot",
                 "[ui_utils][store_until_deleted]") {
    lv_obj_t* slot = nullptr;
    lv_obj_t* obj = lv_obj_create(test_screen());
    const uint32_t base = lv_obj_get_event_count(obj);
    helix::ui::store_until_deleted(&slot, obj);
    helix::ui::store_until_deleted(&slot, obj);
    CHECK(slot == obj);
    CHECK(lv_obj_get_event_count(obj) == base + 1);

    helix::ui::store_until_deleted(&slot, nullptr);
    CHECK(slot == nullptr);
    lv_obj_delete(obj);
    CHECK(slot == nullptr);
}
