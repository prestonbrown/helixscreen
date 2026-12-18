// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_estop_confirmation.cpp
 * @brief The E-Stop confirmation cycle: first press asks, second press confirms,
 *        and a dialog dismissed any other way never leaves the button dead.
 *        The lock screen's E-Stop has no dialog and fires only on a full hold (#2258).
 *
 * The navbar E-Stop stays above modal backdrops, so it can be pressed again while
 * its own confirmation is up. The dialog handle must clear itself when the dialog
 * object is freed, or a backdrop tap leaves it set and every later press reads as
 * "already visible" (#1795).
 *
 * Run with: ./build/bin/helix-tests "[estop][confirmation]"
 */

#include "ui_emergency_stop.h"
#include "ui_lock_screen.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

namespace {

using Access = EmergencyStopOverlayTestAccess;

/// Counts stop requests and never answers them, so no recovery dialog follows.
class CountingApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;

    void emergency_stop(SuccessCallback, ErrorCallback) override {
        ++stop_requests;
    }

    int stop_requests = 0;
};

class EstopConfirmationFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    CountingApi counting_api{client, state()};
    EmergencyStopOverlay& estop = EmergencyStopOverlay::instance();

    EstopConfirmationFixture() {
        estop.init(state(), &counting_api);
        estop.create();
        estop.set_require_confirmation(true);
        settle();
    }

    ~EstopConfirmationFixture() override {
        estop.set_require_confirmation(false);
        Access::reset_recovery_reason(estop);
        Access::reset_dependencies(estop);
        settle();
    }

    void settle() {
        process_lvgl(20);
        helix::ui::UpdateQueue::instance().drain();
    }

    void press() {
        Access::handle_click(estop);
        settle();
    }

    bool dialog_up() const {
        return Access::confirmation_dialog(estop) != nullptr;
    }
};

} // namespace

TEST_CASE_METHOD(EstopConfirmationFixture, "E-Stop: the first press asks for confirmation",
                 "[estop][confirmation]") {
    REQUIRE_FALSE(dialog_up());

    press();

    CHECK(dialog_up());
    CHECK(counting_api.stop_requests == 0);
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: a confirmation closed by a backdrop tap does not kill the button",
                 "[estop][confirmation][1795]") {
    press();
    REQUIRE(dialog_up());

    // A backdrop tap or ESC hides the modal without going through the overlay.
    helix::ui::modal_hide(Access::confirmation_dialog(estop));
    settle();
    REQUIRE_FALSE(dialog_up());

    press();

    CHECK(dialog_up());
    CHECK(counting_api.stop_requests == 0);
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: a second press while the dialog is up confirms, exactly once",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    press();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: cancel sends nothing and the next press starts the cycle again",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    Access::estop_dialog_cancel_clicked();
    settle();

    CHECK(counting_api.stop_requests == 0);
    CHECK_FALSE(dialog_up());

    press();
    CHECK(dialog_up());
    CHECK(counting_api.stop_requests == 0);
}

TEST_CASE_METHOD(EstopConfirmationFixture, "E-Stop: the confirm button stops once and closes",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    Access::estop_dialog_confirm_clicked();
    settle();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: with confirmation off a press stops at once and shows no dialog",
                 "[estop][confirmation]") {
    estop.set_require_confirmation(false);

    press();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: a recovery dialog dismissed by hand does not block the next one",
                 "[estop][confirmation][recovery]") {
    REQUIRE(Access::show_recovery_for_main(estop, RecoveryReason::DISCONNECTED));
    settle();
    REQUIRE(Access::recovery_dialog(estop) != nullptr);

    helix::ui::modal_hide(Access::recovery_dialog(estop));
    settle();
    REQUIRE(Access::recovery_dialog(estop) == nullptr);

    Access::reset_recovery_reason(estop);
    REQUIRE(Access::show_recovery_for_main(estop, RecoveryReason::DISCONNECTED));
    settle();

    CHECK(Access::recovery_dialog(estop) != nullptr);
}

namespace {

/// The lock screen up during a print, with a finger on its E-Stop.
struct LockEstopFixture : EstopConfirmationFixture {
    LockEstopFixture() {
        auto& lock = helix::ui::LockScreenOverlay::instance();
        lock.hide();
        process_lvgl(20);
        visible_ = lv_xml_get_subject(nullptr, "estop_visible");
        REQUIRE(visible_ != nullptr);
        saved_visible_ = lv_subject_get_int(visible_);
        lv_subject_set_int(visible_, 1);
        lock.show();
        REQUIRE(lock.is_visible());
        UITest::init(test_screen());

        lv_obj_t* fab = lv_obj_find_by_name(lv_layer_top(), "estop_fab");
        REQUIRE(fab != nullptr);
        lv_obj_update_layout(lv_layer_top());
        REQUIRE_FALSE(lv_obj_is_hidden(lv_obj_get_parent(lv_obj_get_parent(fab))));
        lv_area_t a;
        lv_obj_get_coords(fab, &a);
        x_ = (a.x1 + a.x2) / 2;
        y_ = (a.y1 + a.y2) / 2;
    }
    ~LockEstopFixture() override {
        UITest::cleanup();
        helix::ui::LockScreenOverlay::instance().hide();
        process_lvgl(20);
        lv_subject_set_int(visible_, saved_visible_);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Finger down on the E-Stop; the press is read at once.
    void press() {
        REQUIRE(UITest::press_at(x_, y_));
        held_ms_ = 50; // press_at() keeps the finger down this long
    }
    /// Keeps the finger still until @p ms after the press, then lets LVGL read it.
    void hold_until(uint32_t ms) {
        REQUIRE(ms >= held_ms_);
        lv_tick_inc(ms - held_ms_);
        REQUIRE(UITest::move_to(x_, y_));
        held_ms_ = ms + 50;
        helix::ui::UpdateQueue::instance().drain();
    }
    void release() {
        REQUIRE(UITest::release());
        helix::ui::UpdateQueue::instance().drain();
    }
    static int fill() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "lock_estop_hold_progress"));
    }

    lv_subject_t* visible_ = nullptr;
    int saved_visible_ = 0;
    int32_t x_ = 0;
    int32_t y_ = 0;
    uint32_t held_ms_ = 0;
};

constexpr uint32_t kHoldMs = EmergencyStopOverlay::kLockEstopHoldMs;

} // namespace

TEST_CASE_METHOD(LockEstopFixture,
                 "a press shorter than the hold on the lock screen E-Stop stops nothing",
                 "[estop][confirmation][2258]") {
    press();
    release();
    CHECK(counting_api.stop_requests == 0);

    press();
    hold_until(kHoldMs - 100);
    release();
    CHECK(counting_api.stop_requests == 0);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(LockEstopFixture, "holding the lock screen E-Stop through the fill stops once",
                 "[estop][confirmation][2258]") {
    // The lock screen is on lv_layer_top, above any modal: the hold is the
    // confirmation, and no dialog opens hidden behind it.
    press();
    hold_until(kHoldMs / 2);
    CHECK(fill() == 50);
    CHECK(counting_api.stop_requests == 0);

    hold_until(kHoldMs);
    CHECK(counting_api.stop_requests == 1);
    hold_until(kHoldMs + 500);
    release();
    CHECK(counting_api.stop_requests == 1);
    CHECK(fill() == 0);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(LockEstopFixture, "letting go of the lock screen E-Stop mid-hold empties the fill",
                 "[estop][confirmation][2258]") {
    press();
    hold_until(kHoldMs * 3 / 4);
    REQUIRE(fill() == 75);
    release();
    CHECK(fill() == 0);

    // The next press starts over rather than finishing the earlier hold.
    press();
    hold_until(kHoldMs / 2);
    CHECK(fill() == 50);
    CHECK(counting_api.stop_requests == 0);
    release();
}

TEST_CASE_METHOD(LockEstopFixture, "a lock screen E-Stop hold the print outlives stops nothing",
                 "[estop][confirmation][2258]") {
    press();
    hold_until(kHoldMs / 2);
    REQUIRE(fill() == 50);

    // The job ends with the finger still down: the button hides, the press goes on.
    lv_subject_set_int(visible_, 0);
    hold_until(kHoldMs + 500);
    CHECK(counting_api.stop_requests == 0);
    CHECK(fill() == 0);
    release();
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "a second tap on the navbar E-Stop over its own confirmation stops",
                 "[estop][confirmation][modal_covers_navbar]") {
    lv_subject_t* visible = lv_xml_get_subject(nullptr, "estop_visible");
    REQUIRE(visible != nullptr);
    const int saved = lv_subject_get_int(visible);
    lv_obj_t* navbar =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
    REQUIRE(navbar != nullptr);
    NavigationManager::instance().wire_events(navbar);
    lv_obj_t* estop = NavigationManager::instance().navbar_estop();
    REQUIRE(estop != nullptr);
    lv_subject_set_int(visible, 1);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(test_screen());

    lv_area_t button;
    lv_obj_get_coords(estop, &button);
    lv_point_t spot{(button.x1 + button.x2) / 2, (button.y1 + button.y2) / 2};
    // What a finger at the E-Stop's spot reaches, given whatever is on top.
    auto tap = [&] {
        lv_obj_t* hit = lv_indev_search_obj(test_screen(), &spot);
        REQUIRE(hit != nullptr);
        lv_obj_send_event(hit, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        return hit;
    };

    CHECK(tap() == estop);
    REQUIRE(dialog_up());
    REQUIRE(counting_api.stop_requests == 0);

    CHECK(tap() == estop);
    CHECK(counting_api.stop_requests == 1);

    lv_subject_set_int(visible, saved);
    helix::ui::UpdateQueue::instance().drain();
}
