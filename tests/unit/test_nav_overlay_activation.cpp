// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nav_overlay_activation.cpp
 * @brief Overlay-close activation and expected-disconnect latches (#1245)
 *
 * Closing an overlay activates the panel it restored exactly once, and only after
 * that panel is un-hidden. mark_disconnect_expected() survives a still-undrained
 * CONNECTED apply.
 */

#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_panel_base.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/scoped_platform_tier.h"
#include "app_globals.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "panel_lifecycle.h"
#include "platform_capabilities.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "system/telemetry_manager.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// Main-panel stand-in. Records how many times the close path activated it and
/// whether its widget was actually on screen at that moment — the two things
/// go_back has to get right.
class RecordingPanel : public PanelBase {
  public:
    RecordingPanel() : PanelBase(get_printer_state(), nullptr) {}

    void init_subjects() override {}
    const char* get_name() const override {
        return "RecordingPanel";
    }
    const char* get_xml_component_name() const override {
        return "recording_panel";
    }

    void on_activate() override {
        ++activates;
        if (widget) {
            visible_on_last_activate = !lv_obj_is_hidden(widget);
        }
        if (navigate_to_home_on_activate) {
            // One-shot, mirroring PrintSelectPanel's Print-Last flow: on_activate
            // decides the panel is done and hands control to Home.
            navigate_to_home_on_activate = false;
            NavigationManager::instance().set_active(PanelId::Home);
        }
    }
    void on_deactivating(DeactivateReason) override {
        ++deactivates;
    }

    lv_obj_t* widget = nullptr;
    int activates = 0;
    int deactivates = 0;
    bool visible_on_last_activate = false;
    bool navigate_to_home_on_activate = false;
};

/// Unhidden children of the top layer, where the loading pill lives.
uint32_t shown_top_layer_children() {
    uint32_t shown = 0;
    lv_obj_t* layer = lv_layer_top();
    for (uint32_t i = 0; i < lv_obj_get_child_count(layer); ++i) {
        if (!lv_obj_is_hidden(lv_obj_get_child(layer, i))) {
            ++shown;
        }
    }
    return shown;
}

class RecordingOverlay : public IPanelLifecycle {
  public:
    void on_activate() override {
        ++activates;
        top_layer_shown_on_activate = shown_top_layer_children();
    }
    void on_deactivate(DeactivateReason) override {
        ++deactivates;
    }
    const char* get_name() const override {
        return "RecordingOverlay";
    }
    bool is_destination() const override {
        return destination;
    }

    bool destination = false;
    int activates = 0;
    int deactivates = 0;
    uint32_t top_layer_shown_on_activate = 0;
};

/**
 * @brief NavigationManager seeded the way the running app has it
 *
 * Two real main-panel widgets in the widget array, matching panel instances
 * registered, and panel_stack_[0] holding the active one (set_panels does that).
 * Animations are turned OFF for the whole fixture: that is the deterministic
 * path — the no-animation branch runs inline inside go_back, where a
 * double-activation shows up in the same drain instead of an lv_timer tick later.
 */
class OverlayActivationFixture : public LVGLUITestFixture {
  public:
    OverlayActivationFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);

        auto& nav = NavigationManager::instance();

        home_widget_ = lv_obj_create(test_screen());
        controls_widget_ = lv_obj_create(test_screen());

        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_widget_;
        panels[static_cast<int>(PanelId::Controls)] = controls_widget_;
        nav.set_panels(panels); // active is Home by default → stack = [home_widget_]

        home_panel_.widget = home_widget_;
        controls_panel_.widget = controls_widget_;
        nav.register_panel_instance(PanelId::Home, &home_panel_);
        nav.register_panel_instance(PanelId::Controls, &controls_panel_);

        overlay_ = lv_obj_create(test_screen());
        lv_obj_set_hidden(overlay_, true);
        nav.register_overlay_instance(overlay_, &overlay_lifecycle_);
    }

    ~OverlayActivationFixture() override {
        auto& nav = NavigationManager::instance();
        // Drop the registrations BEFORE the mock objects die: the base fixture's
        // cleanup still walks NavigationManager, and the panel slots are raw
        // pointers into this fixture.
        nav.register_panel_instance(PanelId::Home, nullptr);
        nav.register_panel_instance(PanelId::Controls, nullptr);
        nav.unregister_overlay_instance(overlay_);
        drain();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Open the overlay over whatever main panel is active, and settle.
    void open_overlay() {
        NavigationManager::instance().push_overlay(overlay_);
        drain();
    }

    lv_obj_t* home_widget_ = nullptr;
    lv_obj_t* controls_widget_ = nullptr;
    lv_obj_t* overlay_ = nullptr;
    RecordingPanel home_panel_;
    RecordingPanel controls_panel_;
    RecordingOverlay overlay_lifecycle_;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(OverlayActivationFixture,
                 "Navigation from on_activate survives the overlay close that triggered it",
                 "[navigation][overlay][lifecycle][1245]") {
    auto& nav = NavigationManager::instance();

    nav.set_active(PanelId::Controls);
    drain();
    REQUIRE(nav.get_active() == PanelId::Controls);

    overlay_lifecycle_.destination = true; // hides the panel it covers
    open_overlay();
    REQUIRE(lv_obj_is_hidden(controls_widget_));

    // The Print-Last shape: the panel beneath the overlay decides, from its own
    // on_activate(), that it is finished and hands off to Home.
    controls_panel_.navigate_to_home_on_activate = true;
    controls_panel_.activates = 0;
    home_panel_.activates = 0;

    nav.go_back();
    drain();

    REQUIRE(controls_panel_.activates == 1);
    REQUIRE(nav.get_active() == PanelId::Home);
    REQUIRE(nav.is_panel_in_stack(home_widget_));
    REQUIRE_FALSE(lv_obj_is_hidden(home_widget_));
    REQUIRE(lv_obj_is_hidden(controls_widget_));
}

TEST_CASE_METHOD(OverlayActivationFixture,
                 "A navbar tap over an overlay activates the panel it shows once",
                 "[navigation][overlay][lifecycle]") {
    auto& nav = NavigationManager::instance();
    open_overlay();
    REQUIRE(home_panel_.deactivates == 1);
    home_panel_.activates = 0;
    controls_panel_.activates = 0;
    home_panel_.visible_on_last_activate = false;

    SECTION("the panel already under the overlay is re-activated, once visible") {
        // set_active() short-circuits on the active panel, so the switch must do it.
        NavigationManagerTestAccess::switch_to_panel(nav, PanelId::Home);
        drain();
        REQUIRE_FALSE(lv_obj_is_hidden(home_widget_));
        REQUIRE(home_panel_.activates == 1);
        REQUIRE(home_panel_.visible_on_last_activate);
    }
    SECTION("a different panel: only the target") {
        NavigationManagerTestAccess::switch_to_panel(nav, PanelId::Controls);
        drain();
        REQUIRE(nav.get_active() == PanelId::Controls);
        REQUIRE(controls_panel_.activates == 1);
        REQUIRE(home_panel_.activates == 0);
    }
    SECTION("a panel set_active already activated under the overlay is not re-activated") {
        nav.set_active(PanelId::Controls);
        drain();
        REQUIRE(controls_panel_.activates == 1);
        REQUIRE(nav.has_open_overlays());

        NavigationManagerTestAccess::switch_to_panel(nav, PanelId::Controls);
        drain();
        REQUIRE_FALSE(lv_obj_is_hidden(controls_widget_));
        REQUIRE(controls_panel_.activates == 1);
    }
    REQUIRE_FALSE(nav.has_open_overlays());
}

TEST_CASE_METHOD(OverlayActivationFixture,
                 "Navbar tap during a close slide-out still runs that overlay's close callback",
                 "[navigation][overlay][lifecycle]") {
    auto& nav = NavigationManager::instance();
    // The close callback of a popped overlay waits for its slide-out, so this case
    // needs the real animations rather than the fixture's inline close path.
    DisplaySettingsManager::instance().set_animations_enabled(true);
    int closes = 0;
    nav.register_overlay_close_callback(overlay_, [&closes] { ++closes; });

    open_overlay();
    process_lvgl(500); // slide-in complete
    nav.go_back();
    drain(); // popped; the slide-out is animating and the callback waits for its end
    REQUIRE(closes == 0);

    NavigationManagerTestAccess::switch_to_panel(nav, PanelId::Controls);
    drain();
    process_lvgl(500); // deferred callbacks, then whatever is left of the slide-out
    CHECK(closes == 1);
}

TEST_CASE_METHOD(OverlayActivationFixture, "A push dismissed before it drains never shows",
                 "[navigation][overlay][pending_push]") {
    auto& nav = NavigationManager::instance();
    nav.push_overlay(overlay_);
    SECTION("by go_back") {
        nav.go_back();
    }
    SECTION("by close_overlay") {
        nav.close_overlay(overlay_);
    }
    drain();

    CHECK(overlay_lifecycle_.activates == 0);
    // Owners release what show() primed in on_deactivate(), so a cancelled
    // open still closes.
    CHECK(overlay_lifecycle_.deactivates == 1);
    CHECK(home_panel_.deactivates == 0);
    CHECK_FALSE(nav.is_push_pending(overlay_));
    CHECK_FALSE(nav.has_open_overlays());
    CHECK(lv_obj_is_hidden(overlay_));
}

TEST_CASE_METHOD(OverlayActivationFixture, "The loading pill shows over a slow build and lifts",
                 "[navigation][overlay][pending_push][loading_pill]") {
    auto& nav = NavigationManager::instance();
    const uint32_t shown_before = shown_top_layer_children();
    uint32_t shown_in_build = 0;

    SECTION("painted before the build, under which the overlay activates") {
        ScopedTier tier(helix::PlatformTier::EMBEDDED);
        int renders = 0;
        lv_display_t* disp = lv_display_get_default();
        lv_event_cb_t count_render = [](lv_event_t* e) {
            ++*static_cast<int*>(lv_event_get_user_data(e));
        };
        lv_display_add_event_cb(disp, count_render, LV_EVENT_RENDER_READY, &renders);
        int renders_in_build = 0;
        helix::nav::build_under_loading_pill([&]() {
            shown_in_build = shown_top_layer_children();
            renders_in_build = renders;
            nav.push_overlay(overlay_);
        });
        lv_display_remove_event_cb_with_user_data(disp, count_render, &renders);
        CHECK(shown_in_build == shown_before + 1);
        CHECK(renders_in_build > 0);

        drain();
        CHECK(overlay_lifecycle_.activates == 1);
        CHECK(overlay_lifecycle_.top_layer_shown_on_activate == shown_before + 1);
    }
    SECTION("lifted when the push is cancelled") {
        ScopedTier tier(helix::PlatformTier::BASIC);
        helix::nav::build_under_loading_pill([&]() {
            nav.push_overlay(overlay_);
            nav.close_overlay(overlay_);
        });
        drain();
        CHECK(overlay_lifecycle_.activates == 0);
        CHECK_FALSE(nav.has_open_overlays());
    }
    SECTION("not shown on the standard tier") {
        ScopedTier tier(helix::PlatformTier::STANDARD);
        nav.build_under_loading_pill([&]() { shown_in_build = shown_top_layer_children(); });
        CHECK(shown_in_build == shown_before);
    }
    SECTION("not shown under a panel switch's pill") {
        ScopedTier tier(helix::PlatformTier::EMBEDDED);
        NavigationManagerTestAccess::set_nav_scrim_active(nav, true);
        nav.build_under_loading_pill([&]() { shown_in_build = shown_top_layer_children(); });
        NavigationManagerTestAccess::set_nav_scrim_active(nav, false);
        CHECK(shown_in_build == shown_before);
    }

    drain();
    CHECK(shown_top_layer_children() == shown_before);
}

// mark_disconnect_expected() — one-shot, immune to callback ordering

namespace {

/// Adds the connection-state observer that only wire_events() installs. A bare
/// widget is enough: wire_events looks its nav buttons up by name and skips the
/// ones it cannot find, then registers the observers unconditionally.
class ConnectionGatingFixture : public OverlayActivationFixture {
  public:
    ConnectionGatingFixture() {
        fake_navbar_ = lv_obj_create(test_screen());
        NavigationManager::instance().wire_events(fake_navbar_);

        conn_ = get_printer_state().network_state().get_printer_connection_state_subject();
        REQUIRE(conn_ != nullptr);

        // Known-not-connected starting point, fully drained.
        lv_subject_set_int(conn_, static_cast<int>(ConnectionState::DISCONNECTED));
        drain();

        NavigationManager::instance().set_active(PanelId::Controls);
        drain();
    }

    void connect_undrained() {
        lv_subject_set_int(conn_, static_cast<int>(ConnectionState::CONNECTED));
    }
    void disconnect_undrained() {
        lv_subject_set_int(conn_, static_cast<int>(ConnectionState::DISCONNECTED));
    }

    lv_obj_t* fake_navbar_ = nullptr;
    lv_subject_t* conn_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(ConnectionGatingFixture, "Expected-disconnect latch is consumed, not sticky",
                 "[navigation][connection][overlay][1245]") {
    auto& nav = NavigationManager::instance();

    connect_undrained();
    nav.mark_disconnect_expected();
    disconnect_undrained();
    drain();
    REQUIRE(nav.get_active() == PanelId::Controls);

    // Second round, no new mark: the latch must have been spent by the first
    // falling edge, so this disconnect is treated as real.
    nav.set_active(PanelId::Controls);
    open_overlay();
    connect_undrained();
    drain();
    disconnect_undrained();
    drain();

    REQUIRE(nav.get_active() == PanelId::Home);
    REQUIRE_FALSE(nav.has_open_overlays());
}

TEST_CASE_METHOD(OverlayActivationFixture,
                 "Telemetry names the top overlay by its root object, through pushes and pops",
                 "[navigation][overlay][telemetry]") {
    auto& nav = NavigationManager::instance();
    auto& tm = TelemetryManager::instance();
    const auto dir = std::filesystem::temp_directory_path() /
                     ("helix_nav_telemetry_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    tm.shutdown();
    tm.init(dir.string());
    tm.set_enabled(true);
    tm.clear_queue();

    lv_obj_set_name(overlay_, "first_overlay");
    open_overlay();
    tm.record_panel_usage();
    CHECK(telemetry_context::top_overlay() == "first_overlay");

    auto queue = tm.get_queue_snapshot();
    tm.set_enabled(false);
    tm.shutdown();
    std::filesystem::remove_all(dir);
    auto it = std::find_if(queue.begin(), queue.end(), [](const nlohmann::json& e) {
        return e.value("event", "") == "panel_usage";
    });
    REQUIRE(it != queue.end());
    const auto& visits = (*it)["overlay_visits"];
    CHECK(visits.value("first_overlay", 0) == 1); // not the lifecycle's display name
    CHECK_FALSE(visits.contains("RecordingOverlay"));

    lv_obj_t* second = lv_obj_create(test_screen());
    lv_obj_set_hidden(second, true);
    RecordingOverlay second_lifecycle; // unnamed root: the lifecycle name stands in
    nav.register_overlay_instance(second, &second_lifecycle);
    nav.push_overlay(second);
    drain();
    CHECK(telemetry_context::top_overlay() == "RecordingOverlay");

    nav.go_back();
    drain();
    CHECK(telemetry_context::top_overlay() == "first_overlay");

    nav.push_overlay(second);
    drain();
    nav.close_overlay(overlay_); // buried under `second`
    drain();
    CHECK(telemetry_context::top_overlay() == "RecordingOverlay");
    nav.go_back();
    drain();
    CHECK(telemetry_context::top_overlay().empty());

    open_overlay();
    NavigationManagerTestAccess::switch_to_panel(nav, PanelId::Home); // clears the stack
    drain();
    CHECK(telemetry_context::top_overlay().empty());

    open_overlay();
    REQUIRE(telemetry_context::top_overlay() == "first_overlay");
    NavigationManagerTestAccess::clear_overlay_stack(nav); // connection loss
    drain();
    CHECK(telemetry_context::top_overlay().empty());

    nav.unregister_overlay_instance(second);
    drain();
    lv_obj_delete(second);
}

TEST_CASE_METHOD(OverlayActivationFixture, "Deleting a root with a pending push drops the push",
                 "[navigation][overlay][pending_push]") {
    auto& nav = NavigationManager::instance();

    nav.push_overlay(overlay_);
    lv_obj_t* deleted = overlay_;
    lv_obj_delete(overlay_);
    overlay_ = nullptr;

    // A new overlay allocated at the freed address must not read as already
    // opening, nor be pushed by the dead root's queued push.
    CHECK_FALSE(nav.is_push_pending(deleted));
    drain();
    CHECK(overlay_lifecycle_.activates == 0);
    CHECK_FALSE(nav.has_open_overlays());
}
