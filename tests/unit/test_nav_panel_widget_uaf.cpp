// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nav_panel_widget_uaf.cpp
 * @brief NavigationManager must not write through a deleted panel widget
 *
 * A panel change is applied through the UpdateQueue, so one queued before a
 * teardown lands after it. Each slot is a WidgetRef that clears on delete.
 */

#include "../../include/ui_nav_manager.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "core/update_queue.h"
#include "lvgl/lvgl.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Real NavigationManager over plain panel widgets.
class NavPanelWidgetUafFixture : public LVGLTestFixture {
  public:
    NavPanelWidgetUafFixture() {
        NavigationManager::instance().init();

        for (int i = 0; i < kUiPanelCount; i++) {
            panels_[i] = lv_obj_create(test_screen());
            REQUIRE(panels_[i] != nullptr);
        }
        NavigationManager::instance().set_panels(panels_);

        // Every slot must actually hold a widget, or a "no crash" result would
        // be the null check passing rather than the guard working.
        for (int i = 0; i < kUiPanelCount; i++) {
            REQUIRE(NavigationManager::instance().get_panel_widget(static_cast<PanelId>(i)) ==
                    panels_[i]);
        }
    }

    ~NavPanelWidgetUafFixture() override {
        // Drain while the subjects the deferred applies read are still alive;
        // the base destructor's drain runs after teardown, too late to be the
        // only one.
        helix::ui::UpdateQueue::instance().drain();
        NavigationManager::instance().deinit_subjects();
    }

    lv_obj_t* panel(PanelId id) {
        return panels_[static_cast<int>(id)];
    }

    /// Delete one panel the way a teardown would: nav gets no call, only LVGL's
    /// own LV_EVENT_DELETE.
    void delete_panel(PanelId id) {
        int idx = static_cast<int>(id);
        REQUIRE(panels_[idx] != nullptr);
        lv_obj_delete(panels_[idx]);
        panels_[idx] = nullptr;
    }

  private:
    lv_obj_t* panels_[kUiPanelCount] = {nullptr};
};

} // namespace

TEST_CASE_METHOD(NavPanelWidgetUafFixture,
                 "NavigationManager drops every widget pointer when its widget dies",
                 "[nav][navigation][teardown][uaf]") {
    auto& nav = NavigationManager::instance();
    // The sweep writes LV_OBJ_FLAG_HIDDEN through every non-null slot, so a
    // slot still pointing at freed memory faults here.
    auto sweep = [&nav](PanelId id) {
        NavigationManagerTestAccess::handle_active_panel_change(nav, id);
    };

    lv_obj_t* doomed = panel(PanelId::Settings);
    delete_panel(PanelId::Settings);
    CHECK(nav.get_panel_widget(PanelId::Settings) == nullptr);
    const auto& stack = NavigationManagerTestAccess::panel_stack(nav);
    CHECK(std::find(stack.begin(), stack.end(), doomed) == stack.end());
    sweep(PanelId::Home);
    CHECK(lv_obj_is_hidden(panel(PanelId::Home)) == false);
    CHECK(lv_obj_is_hidden(panel(PanelId::Controls)) == true);

    // The widget a swap displaced is still hooked: its delete must not blank the
    // successor's slot, and the successor needs the same protection.
    lv_obj_t* replacement = lv_obj_create(test_screen());
    nav.replace_panel_widget(PanelId::Filament, replacement);
    delete_panel(PanelId::Filament);
    CHECK(nav.get_panel_widget(PanelId::Filament) == replacement);
    sweep(PanelId::Filament);
    CHECK(lv_obj_is_hidden(replacement) == false);
    lv_obj_delete(replacement);
    CHECK(nav.get_panel_widget(PanelId::Filament) == nullptr);
    sweep(PanelId::Home);
    CHECK(lv_obj_is_hidden(panel(PanelId::Home)) == false);

    // Stale, the app layout pointer misidentifies whichever screen child LVGL
    // later parks at the same address.
    lv_obj_t* app_layout = lv_obj_create(test_screen());
    nav.set_app_layout(app_layout);
    REQUIRE(NavigationManagerTestAccess::app_layout_widget(nav) == app_layout);
    lv_obj_delete(app_layout);
    CHECK(NavigationManagerTestAccess::app_layout_widget(nav) == nullptr);
}

TEST_CASE_METHOD(NavPanelWidgetUafFixture,
                 "NavigationManager panel change queued before a teardown survives the drain",
                 "[nav][navigation][teardown][uaf]") {
    // set_active() publishes the subject; the sweep itself is queued.
    NavigationManager::instance().set_active(PanelId::Settings);

    // The panels die while that apply is still queued.
    delete_panel(PanelId::Settings);
    delete_panel(PanelId::Controls);

    CHECK(NavigationManager::instance().get_panel_widget(PanelId::Settings) == nullptr);
    CHECK(NavigationManager::instance().get_panel_widget(PanelId::Controls) == nullptr);

    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_obj_is_hidden(panel(PanelId::Home)) == true);
}
