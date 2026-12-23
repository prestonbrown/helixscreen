// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_rotation_setting.cpp
 * @brief Screen rotation setting: persistence, validation, and the settings row
 */

#include "ui_settings_display.h"
#include "ui_test_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "display_settings_manager.h"
#include "rotation_probe.h"
#include "screensaver_registry.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture,
                 "DisplayRotation: a value that is no quarter turn is refused, and reads as 0",
                 "[display_settings][rotation]") {
    Config* config = Config::get_instance();
    auto& dsm = DisplaySettingsManager::instance();
    for (int bad : {45, -90, 360, 1, 271, 12345}) {
        CAPTURE(bad);
        dsm.set_display_rotation(180);
        CHECK_FALSE(dsm.set_display_rotation(bad));
        CHECK(config->get<int>("/display/rotate", -1) == 180);
        // Hand-edited settings.json: the getter reports what the screen really does.
        config->set<int>("/display/rotate", bad);
        CHECK(dsm.get_display_rotation() == 0);
    }
}

// Screen Orientation: the apps' live rotation policy (#1261, #2122)

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ScreenOrientation: the row shows only in the apps and follows the setting",
                 "[display_settings][runtime-rotation][ui]") {
    auto& dsm = DisplaySettingsManager::instance();
    lv_subject_t* is_app = lv_xml_get_subject(nullptr, "settings_is_sandboxed_app");
    REQUIRE(is_app != nullptr);
    const int was_app = lv_subject_get_int(is_app);

    helix::settings::get_display_settings_overlay().register_callbacks();
    lv_subject_set_int(is_app, 1);
    lv_obj_t* overlay = static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "settings_display_overlay", nullptr));
    REQUIRE(overlay != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(overlay, "row_screen_orientation");
    REQUIRE(row != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(row));

    lv_obj_t* dropdown = lv_obj_find_by_name(row, "dropdown");
    REQUIRE(dropdown != nullptr);
    dsm.set_screen_orientation(0);
    CHECK(lv_dropdown_get_selected(dropdown) == 0);

    // Choosing Portrait in the dropdown stores it.
    lv_dropdown_set_selected(dropdown, 2);
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(dsm.get_screen_orientation() == 2);

    // A stored choice shows in the dropdown.
    dsm.set_screen_orientation(1);
    CHECK(lv_dropdown_get_selected(dropdown) == 1);

    lv_subject_set_int(is_app, 0);
    CHECK(lv_obj_is_hidden(row));

    dsm.set_screen_orientation(0);
    lv_subject_set_int(is_app, was_app);
    lv_obj_delete(overlay);
}

// The rows follow their subjects from XML; nothing in C++ hides them. Without a dimmable
// backlight the dim-timeout row also tracks the screensaver choice live.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "DimRow: the dim and screensaver rows follow their subjects and the saver choice",
                 "[display_settings][dim_row][ui]") {
    lv_subject_t* kind = lv_xml_get_subject(nullptr, "settings_dim_row_kind");
    lv_subject_t* has_saver = lv_xml_get_subject(nullptr, "settings_has_screensaver");
    lv_subject_t* type = lv_xml_get_subject(nullptr, "settings_screensaver_type");
    REQUIRE(kind != nullptr);
    REQUIRE(has_saver != nullptr);
    REQUIRE(type != nullptr);

    helix::settings::DisplaySettingsOverlay overlay;
    lv_obj_t* root = overlay.create(lv_screen_active());
    REQUIRE(root != nullptr);
    lv_obj_t* dim = lv_obj_find_by_name(root, "row_display_dim");
    lv_obj_t* saver_after = lv_obj_find_by_name(root, "row_screensaver_after");
    lv_obj_t* picker = lv_obj_find_by_name(root, "row_screensaver");
    lv_obj_t* test_btn = lv_obj_find_by_name(root, "container_test_screensaver");
    REQUIRE(dim != nullptr);
    REQUIRE(saver_after != nullptr);
    REQUIRE(picker != nullptr);
    REQUIRE(test_btn != nullptr);

    using Kind = DisplaySettingsManager::DimRowKind;
    const int kind_before = lv_subject_get_int(kind);
    for (Kind k : {Kind::Hidden, Kind::ScreenDim, Kind::ScreensaverAfter}) {
        CAPTURE(static_cast<int>(k));
        lv_subject_set_int(kind, static_cast<int>(k));
        CHECK(lv_obj_is_hidden(dim) == (k != Kind::ScreenDim));
        CHECK(lv_obj_is_hidden(saver_after) == (k != Kind::ScreensaverAfter));
    }
    lv_subject_set_int(kind, kind_before);

    const int has_before = lv_subject_get_int(has_saver);
    const int type_before = lv_subject_get_int(type);
    for (int on : {0, 1}) {
        lv_subject_set_int(has_saver, on);
        lv_subject_set_int(type, on * 2);
        CHECK(lv_obj_is_hidden(picker) == (on == 0));
        CHECK(lv_obj_is_hidden(test_btn) == (on == 0));
    }
    lv_subject_set_int(has_saver, has_before);
    lv_subject_set_int(type, type_before);

#if HELIX_ENABLE_SCREENSAVER
    DisplaySettingsManager& mgr = DisplaySettingsManager::instance();
    REQUIRE_FALSE(mgr.has_dimming_control());
    Config* config = Config::get_instance();
    const std::string stored_name = config->get<std::string>("/display/screensaver_type", "");
    const int saver_before = mgr.get_screensaver_type();
    const int stored_dim = mgr.get_display_dim_sec();
    const int stored_sleep = mgr.get_display_sleep_sec();

    mgr.set_screensaver_type(static_cast<int>(ScreensaverType::STARFIELD));
    CHECK_FALSE(lv_obj_is_hidden(saver_after));
    CHECK(lv_obj_is_hidden(dim));

    mgr.set_screensaver_type(static_cast<int>(ScreensaverType::OFF));
    CHECK(lv_obj_is_hidden(saver_after));
    CHECK(lv_obj_is_hidden(dim));

    // The first saver after Off, with the timeout on Never, seeds the default timeout,
    // and the open overlay's row shows it at once.
    mgr.set_display_dim_sec(0);
    overlay.init_screensaver_dropdown();
    lv_obj_t* after_dropdown = lv_obj_find_by_name(saver_after, "dropdown");
    REQUIRE(after_dropdown != nullptr);
    overlay.handle_screensaver_changed(1);
    REQUIRE(mgr.get_screensaver_type() != static_cast<int>(ScreensaverType::OFF));
    CHECK(mgr.get_display_dim_sec() == DisplaySettingsManager::kDefaultDimSec);
    CHECK(lv_dropdown_get_selected(after_dropdown) ==
          static_cast<uint32_t>(DisplaySettingsManager::dim_seconds_to_index(
              DisplaySettingsManager::kDefaultDimSec)));

    mgr.set_screensaver_type(saver_before);
    mgr.set_display_dim_sec(stored_dim);
    mgr.set_display_sleep_sec(stored_sleep);
    if (stored_name.empty()) {
        config->get_json("/display").erase("screensaver_type");
    } else {
        config->set<std::string>("/display/screensaver_type", stored_name);
    }
#endif
    lv_obj_delete(root);
}
