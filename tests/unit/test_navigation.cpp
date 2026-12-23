// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_backdrop.h"
#include "ui_nav_manager.h"
#include "ui_panel_base.h"

#include "../../include/theme_manager.h"
#include "../../include/ui_nav_manager.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl/lvgl.h"
#include "panel_lifecycle.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdlib>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::OverlayBackdrop;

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

namespace {

struct BackdropFixture : public LVGLUITestFixture {
    lv_obj_t* make() {
        return lv_obj_create(test_screen());
    }
    static void track(OverlayBackdrop& b, lv_obj_t* overlay, lv_obj_t* backdrop) {
        NavigationManagerTestAccess::track_nested_backdrop(b, overlay, backdrop);
    }
};

} // namespace

TEST_CASE_METHOD(BackdropFixture, "backdrops are retired, rekeyed and scrubbed per overlay",
                 "[navigation][nav_backdrop]") {
    OverlayBackdrop b;
    lv_obj_t *retired = make(), *retired_bd = make(), *old_root = make(), *rekeyed_bd = make();
    lv_obj_t *new_root = make(), *scrubbed = make(), *scrubbed_bd = make();
    lv_obj_t *rest = make(), *rest_bd = make();
    track(b, retired, retired_bd);
    track(b, old_root, rekeyed_bd);
    track(b, scrubbed, scrubbed_bd);
    track(b, rest, rest_bd);

    b.retire(retired);
    CHECK(helix::test::widget_in_tree(retired_bd)); // deletion is deferred
    b.retire(retired);                              // already gone: no-op
    b.rekey(old_root, new_root);
    b.retire(old_root);
    b.scrub(scrubbed);
    b.retire(scrubbed);
    process_lvgl(50);
    CHECK_FALSE(helix::test::widget_in_tree(retired_bd));
    CHECK(helix::test::widget_in_tree(rekeyed_bd));
    CHECK(helix::test::widget_in_tree(rest_bd));

    b.retire(new_root);
    b.retire_all();
    process_lvgl(50);
    CHECK_FALSE(helix::test::widget_in_tree(rekeyed_bd));
    CHECK_FALSE(helix::test::widget_in_tree(rest_bd));
    CHECK(helix::test::widget_in_tree(scrubbed_bd)); // forgotten, never deleted
}

// NavigationManager must not write through a deleted panel widget
//
// A panel change is applied through the UpdateQueue, so one queued before a
// teardown lands after it. Each slot is a WidgetRef that clears on delete.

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

// set_active() activates a panel that is built on first navigation
//
// The ESP32 firmware builds every panel but Home on first navigation. A panel
// reached through set_active() (the home card's Print Files / Recent Prints
// buttons, history, startup redirects) must come up activated like one reached
// from the navbar: an unactivated PrintSelectPanel never asks for its file list.

namespace {

class CountingPanel : public PanelBase {
  public:
    CountingPanel() : PanelBase(get_printer_state(), nullptr) {}

    void init_subjects() override {}
    const char* get_name() const override {
        return "CountingPanel";
    }
    const char* get_xml_component_name() const override {
        return "counting_panel";
    }
    void on_activate() override {
        ++activations;
    }

    int activations = 0;
};

class DeferredBuildFixture : public LVGLUITestFixture {
  public:
    DeferredBuildFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);

        auto& nav = NavigationManager::instance();
        home_widget_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_widget_;
        nav.set_panels(panels);
        nav.register_panel_instance(PanelId::Home, &home_panel_);
        nav.set_active(PanelId::Home);
        drain();

        nav.set_deferred_panel_builder([this](int idx) {
            ++builds_;
            auto& n = NavigationManager::instance();
            const auto id = static_cast<PanelId>(idx);
            n.replace_panel_widget(id, lv_obj_create(test_screen()));
            n.register_panel_instance(id, &deferred_panel_);
        });
    }

    ~DeferredBuildFixture() override {
        auto& nav = NavigationManager::instance();
        nav.set_active(PanelId::Home);
        drain();
        nav.set_deferred_panel_builder({});
        nav.register_panel_instance(PanelId::PrintSelect, nullptr);
        nav.register_panel_instance(PanelId::Home, nullptr);
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        nav.set_panels(panels);
        drain();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    lv_obj_t* home_widget_ = nullptr;
    CountingPanel home_panel_;
    CountingPanel deferred_panel_;
    int builds_ = 0;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(DeferredBuildFixture,
                 "set_active builds a deferred panel and activates it on the first visit",
                 "[nav][deferred_build]") {
    auto& nav = NavigationManager::instance();

    nav.set_active(PanelId::PrintSelect);

    // Synchronously: a caller configures the panel right after set_active()
    // (Recent Prints sets the sort order), so it must already be built and live.
    REQUIRE(builds_ == 1);
    REQUIRE(deferred_panel_.activations == 1);
    REQUIRE(nav.get_panel_widget(PanelId::PrintSelect) != nullptr);

    drain();
    REQUIRE(builds_ == 1);
    REQUIRE(deferred_panel_.activations == 1);
    REQUIRE_FALSE(lv_obj_is_hidden(nav.get_panel_widget(PanelId::PrintSelect)));
}

TEST_CASE_METHOD(OverlayStackFixture, "Out-of-band widget deletion scrubs panel_stack_",
                 "[navigation][overlay][l081]") {
    auto& nav = NavigationManager::instance();
    REQUIRE(nav.is_panel_in_stack(base_));
    MockPanelLifecycle mock_panel, mock_panel2;
    lv_obj_t* overlay = push(mock_panel);
    REQUIRE(nav.is_panel_in_stack(overlay));

    // As OverlayBase::destroy_overlay_ui() does during a klippy-shutdown teardown.
    lv_obj_delete(overlay);
    REQUIRE_FALSE(nav.is_panel_in_stack(overlay));
    REQUIRE(nav.is_panel_in_stack(base_));

    // The next push must not touch the freed previous top.
    lv_obj_t* overlay2 = push(mock_panel2);
    REQUIRE(nav.is_panel_in_stack(overlay2));
    lv_obj_delete(overlay2);
    REQUIRE_FALSE(nav.is_panel_in_stack(overlay2));
}
