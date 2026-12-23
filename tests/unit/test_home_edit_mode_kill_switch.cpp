// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_home_edit_mode_kill_switch.cpp
 * @brief #1245: the Touch & Input toggle and the lock screen both stop the long press that
 *        opens home-grid edit mode.
 *
 * Both checks live in should_suppress_edit_mode() (src/ui/home/ui_panel_home.cpp), reached
 * through the LV_EVENT_LONG_PRESSED handler the XML wires onto the carousel host.
 */

#include "ui_panel_home.h"

#include "home_edit_mode_test_helpers.h"
#include "input_settings_manager.h"
#include "lock_manager.h"
#include "lvgl_test_fixture.h"
#include "panel_widget_manager.h"
#include "system/usage_actions.h"

#include "../catch_amalgamated.hpp"

using helix_test::make_long_press_container;
using helix_test::ScopedHomePanelPage;
using helix_test::ScopedInputSettings;
using helix_test::ScopedLockState;

TEST_CASE_METHOD(LVGLTestFixture, "home edit mode toggle and screen lock gate the long press",
                 "[home][grid_edit][edit_mode][input_settings][lock][1245]") {
    ScopedLockState lock_state;
    auto& lock = helix::LockManager::instance();
    REQUIRE_FALSE(lock.is_locked());
    // No persisted value: the documented default (enabled) reaches the handler.
    ScopedInputSettings input_settings;
    auto& input = helix::InputSettingsManager::instance();

    HomePanel& panel = get_global_home_panel();
    lv_obj_t* container = make_long_press_container(test_screen());
    ScopedHomePanelPage page(panel, container);
    REQUIRE_FALSE(HomePanelTestAccess::edit_mode_active(panel));

    // Leaves edit mode afterwards: an active session never re-tests the entry gate.
    auto hold_enters = [&]() {
        lv_obj_send_event(container, LV_EVENT_LONG_PRESSED, nullptr);
        const bool entered = HomePanelTestAccess::edit_mode_active(panel);
        panel.exit_grid_edit_mode();
        return entered;
    };
    CHECK(hold_enters());

    // The toggle applies live, in both directions.
    input.set_home_edit_mode_enabled(false);
    CHECK_FALSE(input.is_restart_pending());
    CHECK_FALSE(hold_enters());
    CHECK_FALSE(hold_enters());
    input.set_home_edit_mode_enabled(true);
    CHECK(hold_enters());

    // Behind the lock screen a hold is refused, until the PIN clears.
    REQUIRE(lock.set_pin("1234"));
    lock.lock();
    REQUIRE(lock.is_locked());
    CHECK_FALSE(hold_enters());
    REQUIRE(lock.try_unlock("1234", helix::PinSource::Local).result ==
            helix::PinAttempt::Result::Accepted);
    CHECK(hold_enters());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "leaving edit mode counts a layout edit only when the layout changed",
                 "[home][grid_edit][edit_mode][feature_actions]") {
    using helix::usage::Action;
    ScopedLockState lock_state;
    ScopedInputSettings input_settings(true);
    HomePanel& panel = get_global_home_panel();
    lv_obj_t* container = make_long_press_container(test_screen());
    ScopedHomePanelPage page(panel, container);
    auto& config = helix::PanelWidgetManager::instance().get_widget_config("home");
    const uint32_t before = helix::usage::pending(Action::HomeLayoutEdited);

    lv_obj_send_event(container, LV_EVENT_LONG_PRESSED, nullptr);
    REQUIRE(HomePanelTestAccess::edit_mode_active(panel));
    panel.exit_grid_edit_mode();
    CHECK(helix::usage::pending(Action::HomeLayoutEdited) == before);

    lv_obj_send_event(container, LV_EVENT_LONG_PRESSED, nullptr);
    REQUIRE(HomePanelTestAccess::edit_mode_active(panel));
    const int added = config.add_page(config.generate_page_id());
    REQUIRE(added >= 0);
    panel.exit_grid_edit_mode();
    CHECK(helix::usage::pending(Action::HomeLayoutEdited) == before + 1);
    config.remove_page(static_cast<size_t>(added));
}
