// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nav_close_callback_timing.cpp
 * @brief An overlay's close callback never runs before the next LVGL tick
 *
 * Close callbacks delete widgets, and the paths that fire them run inside
 * UpdateQueue drains or LVGL animation callbacks, where a synchronous delete
 * corrupts LVGL's event list (prestonbrown/helixscreen#637). Every path that
 * retires an overlay has to hand the callback to the next tick.
 */

#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class CloseTimingFixture : public LVGLUITestFixture {
  public:
    CloseTimingFixture() {
        home_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_;
        controls_ = lv_obj_create(test_screen());
        panels[static_cast<int>(PanelId::Controls)] = controls_;
        NavigationManager::instance().set_panels(panels);

        lower_ = lv_obj_create(test_screen());
        upper_ = lv_obj_create(test_screen());
        nav().register_overlay_close_callback(lower_, [this] { ++lower_closes_; });
        nav().register_overlay_close_callback(upper_, [this] { ++upper_closes_; });
    }

    ~CloseTimingFixture() override {
        drain();
    }

    static NavigationManager& nav() {
        return NavigationManager::instance();
    }

    static void drain() {
        ui::UpdateQueue::instance().drain_until_empty();
    }

    void stack_both() {
        NavigationManagerTestAccess::set_panel_stack(nav(), {home_, lower_, upper_});
    }

    /// Leave an overlay mid-slide, the state a hide path has to clean up.
    static void dirty_transform(lv_obj_t* overlay) {
        lv_obj_set_style_translate_x(overlay, 40, LV_PART_MAIN);
        lv_obj_set_style_translate_y(overlay, 7, LV_PART_MAIN);
        lv_obj_set_style_transform_scale(overlay, 300, LV_PART_MAIN);
        lv_obj_set_style_opa(overlay, LV_OPA_20, LV_PART_MAIN);
    }

    lv_obj_t* home_ = nullptr;
    lv_obj_t* controls_ = nullptr;
    lv_obj_t* lower_ = nullptr;
    lv_obj_t* upper_ = nullptr;
    int lower_closes_ = 0;
    int upper_closes_ = 0;
};

} // namespace

TEST_CASE_METHOD(CloseTimingFixture, "Every way an overlay is retired defers its close callback",
                 "[navigation][overlay][close_timing]") {
    stack_both();
    dirty_transform(upper_);
    int expected_lower = 1;
    bool hides = true;

    SECTION("clearing the overlay stack") {
        NavigationManagerTestAccess::clear_overlay_stack(nav());
    }
    SECTION("a navbar switch") {
        NavigationManagerTestAccess::switch_to_panel(nav(), PanelId::Controls);
    }
    SECTION("a finished slide-out") {
        NavigationManagerTestAccess::set_panel_stack(nav(), {home_});
        NavigationManagerTestAccess::slide_out_complete(upper_);
        expected_lower = 0;
        hides = false;
    }

    if (hides) {
        // A cached overlay reopens correctly only if it is hidden at its resting transform.
        CHECK(lv_obj_is_hidden(upper_));
        CHECK(lv_obj_get_style_translate_x(upper_, LV_PART_MAIN) == 0);
        CHECK(lv_obj_get_style_translate_y(upper_, LV_PART_MAIN) == 0);
        CHECK(lv_obj_get_style_transform_scale_x(upper_, LV_PART_MAIN) == 256);
        CHECK(lv_obj_get_style_opa(upper_, LV_PART_MAIN) == LV_OPA_COVER);
    }
    CHECK(lower_closes_ == 0);
    CHECK(upper_closes_ == 0);

    process_lvgl(50);
    CHECK(lower_closes_ == expected_lower);
    CHECK(upper_closes_ == 1);
}

TEST_CASE_METHOD(CloseTimingFixture, "Closing a buried overlay defers its callback and backdrop",
                 "[navigation][overlay][close_timing]") {
    stack_both();
    lv_obj_t* backdrop = lv_obj_create(test_screen());
    NavigationManagerTestAccess::set_overlay_backdrop_for(nav(), lower_, backdrop);

    nav().close_overlay(lower_);
    drain();

    CHECK_FALSE(nav().is_panel_in_stack(lower_));
    CHECK(nav().is_panel_on_top(upper_));
    CHECK(lower_closes_ == 0);
    CHECK(helix::test::widget_in_tree(backdrop));

    process_lvgl(50);
    CHECK(lower_closes_ == 1);
    CHECK(upper_closes_ == 0);
    CHECK_FALSE(helix::test::widget_in_tree(backdrop));
}

TEST_CASE_METHOD(CloseTimingFixture, "A close with animations off defers the close callback",
                 "[navigation][overlay][close_timing]") {
    auto& settings = DisplaySettingsManager::instance();
    const bool animations_were_enabled = settings.get_animations_enabled();
    settings.set_animations_enabled(false);

    nav().register_overlay_instance(upper_, nullptr);
    nav().push_overlay(upper_);
    drain();
    REQUIRE(nav().is_panel_on_top(upper_));

    nav().go_back();
    drain();
    CHECK_FALSE(nav().is_panel_in_stack(upper_));
    CHECK(upper_closes_ == 0);

    int expected = 1;
    SECTION("the owner stays registered") {}
    SECTION("the owner is destroyed in the same drain and unregisters") {
        nav().unregister_overlay_instance(upper_);
        expected = 0;
    }
    process_lvgl(50);
    CHECK(upper_closes_ == expected);

    nav().unregister_overlay_instance(upper_);
    settings.set_animations_enabled(animations_were_enabled);
}

TEST_CASE_METHOD(CloseTimingFixture, "close_overlay leaves a main panel on the stack",
                 "[navigation][nav_helpers]") {
    NavigationManagerTestAccess::set_panel_stack(nav(), {home_, controls_});

    nav().close_overlay(controls_);
    drain();

    CHECK(nav().is_panel_on_top(controls_));
    CHECK(nav().is_panel_in_stack(home_));
}

TEST_CASE_METHOD(CloseTimingFixture,
                 "A close callback still runs when a hot-reload rebuild rekeys the root first",
                 "[navigation][overlay][close_timing]") {
    nav().register_overlay_instance(upper_, nullptr);
    NavigationManagerTestAccess::set_panel_stack(nav(), {home_});
    NavigationManagerTestAccess::slide_out_complete(upper_);

    lv_obj_t* rebuilt = lv_obj_create(test_screen());
    nav().rekey_overlay_widget(upper_, rebuilt);
    process_lvgl(50);

    CHECK(upper_closes_ == 1);
    nav().unregister_overlay_instance(rebuilt);
}
