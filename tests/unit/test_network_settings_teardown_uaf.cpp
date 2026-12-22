// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_network_settings_teardown_uaf.cpp
 * @brief The overlay must leave no modal DELETE hook behind when it dies
 *
 * The destructor closes an open modal with an exit animation, so the modal tree
 * outlives the overlay and must not keep a hook into it (#1298, #1341).
 *
 * Tested by reading LVGL's event list rather than triggering the crash, so it
 * fails in a plain build.
 */

#include "ui_overlay_network_settings.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/lvgl_event_hook_probe.h"
#include "../test_helpers/network_settings_overlay_test_access.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using Access = NetworkSettingsOverlayTestAccess;

namespace {

class NetworkOverlayTeardownFixture : public LVGLTestFixture {
  protected:
    /// A locally owned overlay, not get_network_settings_overlay(): the
    /// production instance is destroyed by StaticPanelRegistry::destroy_all(),
    /// and running that destructor while the widget tree still stands is the
    /// whole point of these tests.
    std::unique_ptr<NetworkSettingsOverlay> make_overlay() {
        return std::make_unique<NetworkSettingsOverlay>();
    }

    /// A stand-in for a modal: a real screen child. Assigning it to one of the
    /// overlay's handles arms the watch, exactly as show_password_modal() and
    /// friends do.
    lv_obj_t* watched_modal() {
        lv_obj_t* modal = lv_obj_create(test_screen());
        REQUIRE(modal != nullptr);
        return modal;
    }
};

} // namespace

TEST_CASE_METHOD(NetworkOverlayTeardownFixture,
                 "NetworkSettingsOverlay uninstalls every modal delete hook when destroyed",
                 "[network_settings][teardown][uaf]") {
    auto overlay = make_overlay();

    lv_obj_t* password = watched_modal();
    lv_obj_t* test_modal = watched_modal();
    lv_obj_t* step = watched_modal();
    Access::password_modal(*overlay) = password;
    Access::test_modal(*overlay) = test_modal;
    Access::step_widget(*overlay) = step;
    // Each hook carries the address of its handle, which lives inside the overlay.
    const void* dead_password = &Access::password_modal(*overlay);
    const void* dead_test = &Access::test_modal(*overlay);
    const void* dead_step = &Access::step_widget(*overlay);
    REQUIRE(event_hook_installed(password, dead_password));
    REQUIRE(event_hook_installed(test_modal, dead_test));
    REQUIRE(event_hook_installed(step, dead_step));

    // The modal system kills one while the overlay is still alive; its hook clears
    // that slot and the destructor must walk past it (#1341).
    lv_obj_delete(password);
    REQUIRE(Access::password_modal(*overlay) == nullptr);

    overlay.reset();
    CHECK_FALSE(event_hook_installed(test_modal, dead_test));
    CHECK_FALSE(event_hook_installed(step, dead_step));

    // These outlive the overlay, as they do when an exit animation ends after
    // destroy_all(); a hook still installed would write into freed memory.
    lv_obj_delete(test_modal);
    lv_obj_delete(step);
    process_lvgl(50);
}
