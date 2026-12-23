// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/ui_nav_manager.h"
#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "lvgl/lvgl.h"
#include "panel_lifecycle.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

/// Do-nothing IPanelLifecycle stand-in.
class MockPanelLifecycle : public IPanelLifecycle {
  public:
    void on_activate() override {}
    void on_deactivate(DeactivateReason) override {}
    const char* get_name() const override {
        return "MockPanel";
    }
};

// The navigation stack must never keep a pointer to a widget deleted behind its
// back: LV_EVENT_DELETE hooks scrub it.
class OverlayStackFixture : public LVGLUITestFixture {
  public:
    OverlayStackFixture() {
        base_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = base_;
        NavigationManager::instance().set_panels(panels); // stack = [base_]
    }

    lv_obj_t* push(MockPanelLifecycle& lifecycle) {
        auto& nav = NavigationManager::instance();
        lv_obj_t* overlay = lv_obj_create(test_screen());
        lv_obj_set_hidden(overlay, true);
        nav.register_overlay_instance(overlay, &lifecycle);
        nav.push_overlay(overlay);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        return overlay;
    }

    lv_obj_t* base_ = nullptr;
};

// Without the rekey, go_back() reveals the displaced widget and leaves the
// rebuilt one hidden (#1294).
TEST_CASE_METHOD(OverlayStackFixture,
                 "replace_panel_widget rekeys the main panel beneath an open overlay",
                 "[navigation][overlay][hot_reload]") {
    auto& nav = NavigationManager::instance();
    MockPanelLifecycle mock_panel;
    lv_obj_t* overlay = push(mock_panel);
    REQUIRE(nav.is_panel_on_top(overlay));

    // PanelBase::rebuild() creates the successor with the old widget's visibility.
    lv_obj_t* rebuilt = lv_obj_create(test_screen());
    lv_obj_set_hidden(rebuilt, true);
    nav.replace_panel_widget(PanelId::Home, rebuilt);
    CHECK(nav.is_panel_in_stack(rebuilt));
    CHECK_FALSE(nav.is_panel_in_stack(base_));
    CHECK(nav.is_panel_on_top(overlay));

    nav.go_back();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(nav.is_panel_in_stack(overlay));
    CHECK(nav.is_panel_on_top(rebuilt));
    CHECK_FALSE(lv_obj_is_hidden(rebuilt));
}
