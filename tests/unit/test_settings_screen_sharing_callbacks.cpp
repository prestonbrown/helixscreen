// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Screen Sharing page's toggles act on the setting they show. The XML names its
// callbacks by string and silently skips one that is not registered, so a toggle
// whose callback went missing stays on screen and does nothing. These tests build
// the page the way the overlay does (callbacks registered, then the XML) and drive
// each toggle.

#include "ui_panel_settings.h"
#include "ui_settings_screen_sharing.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/widget_in_tree.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "remote_pointer.h"
#include "remote_screen_service.h"
#include "remote_screen_settings_manager.h"
#include "settings_manager.h"
#include "wake_touch_latch.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct ScreenSharingCallbacksFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;

    ScreenSharingCallbacksFixture() {
        setup_printer_data(*Config::get_instance(), json::object());
        SettingsManager::instance().init_subjects();
        auto& m = RemoteScreenSettingsManager::instance();
        m.deinit_subjects();
        m.init_subjects();
        get_global_settings_panel().init_subjects();
        settings::get_screen_sharing_settings_overlay().register_callbacks();
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "settings_screen_sharing_overlay", nullptr));
        REQUIRE(root_ != nullptr);
        process_lvgl(5);
    }

    ~ScreenSharingCallbacksFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        helix::ui::UpdateQueue::instance().drain();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
        setup_printer_data(*Config::get_instance(), json::object());
        RemoteScreenSettingsManager::instance().on_printer_changed();
    }

    void set_toggle(const char* row, bool on) {
        lv_obj_t* r = lv_obj_find_by_name(root_, row);
        REQUIRE(r != nullptr);
        lv_obj_t* toggle = lv_obj_find_by_name(r, "toggle");
        REQUIRE(toggle != nullptr);
        if (on) {
            lv_obj_add_state(toggle, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(toggle, LV_STATE_CHECKED);
        }
        lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    lv_obj_t* toggle_of(const char* row) {
        lv_obj_t* r = lv_obj_find_by_name(root_, row);
        REQUIRE(r != nullptr);
        lv_obj_t* toggle = lv_obj_find_by_name(r, "toggle");
        REQUIRE(toggle != nullptr);
        return toggle;
    }

    /// Neither @p name nor any container above it on the page is hidden.
    bool shown(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(root_, name);
        REQUIRE(obj != nullptr);
        for (; obj && obj != root_; obj = lv_obj_get_parent(obj)) {
            if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
                return false;
            }
        }
        return true;
    }

    /// Sharing and control on, facing the LAN: the pairing rows' own condition.
    void show_pairing_rows() {
        auto& m = RemoteScreenSettingsManager::instance();
        m.set_enabled(true);
        m.set_control(true);
        m.set_lan_mode(true);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(5);
    }
};

/// Tap @p obj's center through the remote pointer, the device a browser drives the
/// screen with: LVGL's own press and release, as a remote tap arrives.
void remote_tap(lv_obj_t* obj) {
    auto& pointer = helix::remote::RemotePointer::instance();
    REQUIRE(pointer.ensure_created());
    lv_obj_update_layout(obj);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    const int32_t x = (a.x1 + a.x2) / 2;
    const int32_t y = (a.y1 + a.y2) / 2;
    auto read_all = [] {
        for (lv_indev_t* i = lv_indev_get_next(nullptr); i; i = lv_indev_get_next(i)) {
            lv_indev_read(i);
        }
        lv_tick_inc(5);
    };
    // Start released and past the wake latch's rearm window, whatever ran before.
    REQUIRE(pointer.set_logical_state(x, y, false));
    read_all();
    lv_tick_inc(WakeTouchLatch::kRearmMs + 1);
    read_all();
    REQUIRE(pointer.set_logical_state(x, y, true));
    read_all();
    read_all();
    REQUIRE(pointer.set_logical_state(x, y, false));
    read_all();
    read_all();
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(ScreenSharingCallbacksFixture,
                 "Screen Sharing page: the Share Screen toggle drives the setting",
                 "[settings][remote_screen][screen_sharing_callbacks]") {
    auto& m = RemoteScreenSettingsManager::instance();
    REQUIRE_FALSE(m.get_enabled());

    set_toggle("row_remote_screen", true);
    CHECK(m.get_enabled());

    set_toggle("row_remote_screen", false);
    CHECK_FALSE(m.get_enabled());
}

TEST_CASE_METHOD(ScreenSharingCallbacksFixture,
                 "Screen Sharing page: the webcams toggle drives the setting",
                 "[settings][remote_screen][screen_sharing_callbacks]") {
    auto& m = RemoteScreenSettingsManager::instance();
    set_toggle("row_remote_screen", true);
    REQUIRE(m.get_webcam());

    set_toggle("row_remote_webcam", false);
    CHECK_FALSE(m.get_webcam());

    set_toggle("row_remote_webcam", true);
    CHECK(m.get_webcam());
}

TEST_CASE_METHOD(ScreenSharingCallbacksFixture,
                 "Screen Sharing page: the remote control toggle drives the setting",
                 "[settings][remote_screen][screen_sharing_callbacks]") {
    auto& m = RemoteScreenSettingsManager::instance();
    set_toggle("row_remote_screen", true);
    REQUIRE_FALSE(m.get_control());

    set_toggle("row_remote_control", true);
    CHECK(m.get_control());

    set_toggle("row_remote_control", false);
    CHECK_FALSE(m.get_control());
}

TEST_CASE_METHOD(ScreenSharingCallbacksFixture,
                 "Screen Sharing page: turning the pairing code off asks first",
                 "[settings][remote_screen][screen_sharing_callbacks][pairing_off]") {
    auto& m = RemoteScreenSettingsManager::instance();
    show_pairing_rows();
    m.set_pairing_required(true);
    process_lvgl(5);

    set_toggle("row_remote_pairing_required", false);
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK(m.get_pairing_required());

    SECTION("Cancel keeps the code and puts the toggle back") {
        test::answer_top_modal("btn_secondary");
        process_lvgl(5);
        CHECK(m.get_pairing_required());
        CHECK(lv_obj_has_state(toggle_of("row_remote_pairing_required"), LV_STATE_CHECKED));
    }
    SECTION("a backdrop tap keeps the code and puts the toggle back") {
        test::dismiss_top_modal();
        process_lvgl(5);
        CHECK(m.get_pairing_required());
        CHECK(lv_obj_has_state(toggle_of("row_remote_pairing_required"), LV_STATE_CHECKED));
    }
    SECTION("Confirm turns the code off") {
        test::answer_top_modal("btn_primary");
        process_lvgl(5);
        CHECK_FALSE(m.get_pairing_required());
    }
}

TEST_CASE_METHOD(ScreenSharingCallbacksFixture,
                 "Screen Sharing page: turning the pairing code on asks nothing",
                 "[settings][remote_screen][screen_sharing_callbacks][pairing_off]") {
    auto& m = RemoteScreenSettingsManager::instance();
    show_pairing_rows();
    REQUIRE_FALSE(m.get_pairing_required());

    set_toggle("row_remote_pairing_required", true);
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(m.get_pairing_required());
}

TEST_CASE_METHOD(ScreenSharingCallbacksFixture,
                 "Screen Sharing page: a browser's tap cannot turn the pairing code off",
                 "[settings][remote_screen][screen_sharing_callbacks][pairing_off]") {
    auto& m = RemoteScreenSettingsManager::instance();
    // The service installs the check that tells a browser's tap from a finger's.
    Config::get_instance()->set<int>("/remote_screen/port", 0);
    RemoteScreenService::instance().init(nullptr);
    show_pairing_rows();
    lv_obj_t* toggle = toggle_of("row_remote_pairing_required");

    // A remote tap reaches the page: the refusal below is the check, not a missed tap.
    const bool webcam = m.get_webcam();
    remote_tap(toggle_of("row_remote_webcam"));
    REQUIRE(m.get_webcam() != webcam);

    SECTION("a browser may turn it on") {
        remote_tap(toggle);
        process_lvgl(5);
        CHECK(ModalStack::instance().top_dialog() == nullptr);
        CHECK(m.get_pairing_required());
    }
    SECTION("but not off") {
        m.set_pairing_required(true);
        process_lvgl(5);
        REQUIRE(lv_obj_has_state(toggle, LV_STATE_CHECKED));
        remote_tap(toggle);
        process_lvgl(5);
        CHECK(ModalStack::instance().top_dialog() == nullptr);
        CHECK(m.get_pairing_required());
        CHECK(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    }
    RemoteScreenService::instance().shutdown();
}

TEST_CASE_METHOD(
    ScreenSharingCallbacksFixture,
    "Screen Sharing page: the code stays for Web Setup whether or not control needs it",
    "[settings][remote_screen][screen_sharing_callbacks][pairing_off]") {
    auto& m = RemoteScreenSettingsManager::instance();
    CHECK_FALSE(shown("row_remote_pairing_required"));

    show_pairing_rows();
    CHECK(shown("row_remote_pairing_required"));
    // Web Setup pairs with the code even while control needs none.
    CHECK(shown("row_remote_pair_code"));
    CHECK(shown("row_remote_forget"));

    m.set_pairing_required(true);
    process_lvgl(5);
    CHECK(shown("row_remote_pairing_required"));
    CHECK(shown("row_remote_pair_code"));
    CHECK(shown("row_remote_forget"));

    SECTION("behind nginx touch is checked too, so pairing can be required there") {
        m.set_lan_mode(false);
        process_lvgl(5);
        CHECK(shown("row_remote_pairing_required"));
        CHECK(shown("row_remote_pair_code"));
    }
    SECTION("with control off there is nothing to require it for") {
        m.set_control(false);
        process_lvgl(5);
        CHECK_FALSE(shown("row_remote_pairing_required"));
    }
    SECTION("turning sharing off keeps the choice") {
        m.set_enabled(false);
        process_lvgl(5);
        CHECK(m.get_pairing_required());
    }
}

TEST_CASE_METHOD(ScreenSharingCallbacksFixture,
                 "Screen Sharing page: a browser cannot confirm a dialog opened at the printer",
                 "[settings][remote_screen][screen_sharing_callbacks][pairing_off]") {
    auto& m = RemoteScreenSettingsManager::instance();
    Config::get_instance()->set<int>("/remote_screen/port", 0);
    RemoteScreenService::instance().init(nullptr);
    show_pairing_rows();
    m.set_pairing_required(true);
    process_lvgl(5);

    set_toggle("row_remote_pairing_required", false);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* confirm = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(confirm != nullptr);
    remote_tap(confirm);
    process_lvgl(5);
    CHECK(m.get_pairing_required());
    RemoteScreenService::instance().shutdown();
}
