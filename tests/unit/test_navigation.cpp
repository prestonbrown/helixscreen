// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/theme_manager.h"
#include "../../include/ui_nav_manager.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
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

// Test fixture for navigation tests.
//
// Derives from LVGLTestFixture so the UpdateQueue is drained on the way out:
// panel switching notifies subjects, and observe<int> defers every apply,
// so a hand-rolled fixture returns with those applies still queued and hands
// them to whichever test runs next (tests/CLAUDE.md, "inherit, don't hand-roll").
class NavigationTestFixture : public LVGLTestFixture {
  public:
    NavigationTestFixture() {
        // Initialize navigation system
        NavigationManager::instance().init();
    }

    ~NavigationTestFixture() override {
        // Drain BEFORE deinit_subjects(), while the subjects those deferred
        // applies read are still alive. The base destructor drains again, but
        // that one runs after teardown — too late to be the only drain.
        helix::ui::UpdateQueue::instance().drain();

        // Reset singleton state so it doesn't leak between test cases.
        // deinit_subjects() clears observers, panel/overlay tracking,
        // and resets subjects_initialized_ so init() works in the next fixture.
        NavigationManager::instance().deinit_subjects();
    }
};

TEST_CASE_METHOD(NavigationTestFixture, "Invalid panel handling", "[core][navigation]") {
    SECTION("Setting invalid panel ID does not change active panel") {
        PanelId original = NavigationManager::instance().get_active();
        NavigationManager::instance().set_active((PanelId)99); // Invalid panel ID
        REQUIRE(NavigationManager::instance().get_active() == original);
    }
}

/// Puts an int subject back the way it was found, on every exit path. Catch2
/// aborts a case at its first failed REQUIRE, so a restore written as the last
/// statement of the case is skipped exactly when it matters and leaves the
/// subject raised for every test that follows in the shard.
class ScopedSubjectInt {
  public:
    explicit ScopedSubjectInt(lv_subject_t* subject)
        : subject_(subject), saved_(subject ? lv_subject_get_int(subject) : 0) {}
    ~ScopedSubjectInt() {
        if (subject_ != nullptr) {
            lv_subject_set_int(subject_, saved_);
        }
    }

    ScopedSubjectInt(const ScopedSubjectInt&) = delete;
    ScopedSubjectInt& operator=(const ScopedSubjectInt&) = delete;

  private:
    lv_subject_t* subject_;
    int32_t saved_;
};

/**
 * @brief Test fixture for navbar XML binding tests
 *
 * Tests the dual-icon pattern where:
 * - Active/Inactive icons show when connected AND klippy ready
 * - Disabled icons show when disconnected OR klippy not ready
 */
class NavbarIconTestFixture : public LVGLUITestFixture {
  public:
    NavbarIconTestFixture() {
        // Create the navigation bar component
        navbar_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
        if (!navbar_) {
            spdlog::error("[NavbarIconTestFixture] Failed to create navigation_bar!");
            return;
        }

        // NOTE: Don't call process_lvgl() in constructor - mDNS timer processing
        // causes test hangs. Subject changes trigger binding updates synchronously.
    }

    ~NavbarIconTestFixture() override {
        if (navbar_) {
            lv_obj_delete(navbar_);
            navbar_ = nullptr;
        }
    }

    /**
     * @brief Check if an object would be visible (no hidden flag on self or ancestors)
     *
     * Unlike lv_obj_is_visible(), this doesn't require an active screen -
     * it just checks the hidden flag chain, which is what we need for testing
     * XML binding behavior.
     */
    bool is_visible(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(navbar_, name);
        if (!obj) {
            spdlog::warn("[NavbarIconTestFixture] Could not find object: {}", name);
            return false;
        }

        // Check hidden flag on object itself
        if (lv_obj_is_hidden(obj)) {
            return false;
        }

        // Check all ancestors for hidden flag
        lv_obj_t* parent = lv_obj_get_parent(obj);
        while (parent) {
            if (lv_obj_is_hidden(parent)) {
                return false;
            }
            parent = lv_obj_get_parent(parent);
        }

        return true;
    }

    /**
     * @brief Helper to check if an icon is hidden (not visible)
     */
    bool is_hidden(const char* name) {
        return !is_visible(name);
    }

    /**
     * @brief Check whether an icon carries LV_STATE_CHECKED
     */
    bool is_checked(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(navbar_, name);
        if (!obj) {
            spdlog::warn("[NavbarIconTestFixture] Could not find object: {}", name);
            return false;
        }
        return lv_obj_has_state(obj, LV_STATE_CHECKED);
    }

    /**
     * @brief Set nav buttons enabled state directly (combined subject)
     */
    void set_nav_buttons_enabled(bool enabled) {
        lv_subject_set_int(state().network_state().get_nav_buttons_enabled_subject(),
                           enabled ? 1 : 0);
    }

    /**
     * @brief Set active panel
     */
    void set_active_panel(PanelId panel_id) {
        NavigationManager::instance().set_active(panel_id);
    }

    lv_obj_t* navbar_ = nullptr;
};

TEST_CASE_METHOD(NavbarIconTestFixture, "Navbar: icons follow the enabled state and active panel",
                 "[navbar][ui_integration]") {
    REQUIRE(navbar_ != nullptr);
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    ScopedSubjectInt restore_portrait(portrait);

    struct Row {
        const char* name;
        int portrait;
        bool enabled;
        PanelId panel;
        bool controls_checked_active; // which icon of the Controls pair reads as active
    };
    const Row rows[] = {
        {"on Home", 0, true, PanelId::Home, false},
        {"on Controls", 0, true, PanelId::Controls, true},
        {"disabled", 0, false, PanelId::Home, false},
        {"enabled again", 0, true, PanelId::Home, false},
        {"portrait on Home", 1, true, PanelId::Home, false},
        {"portrait on Controls", 1, true, PanelId::Controls, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        lv_subject_set_int(portrait, row.portrait);
        set_nav_buttons_enabled(row.enabled);
        set_active_panel(row.panel);

        // Enabled, neither icon of a pair is hidden: checked state marks the active one.
        for (const char* pair : {"nav_icon_controls", "nav_icon_filament"}) {
            const std::string name = pair;
            CAPTURE(name);
            CHECK(is_hidden((name + "_disabled").c_str()) == row.enabled);
            CHECK(is_visible((name + "_inactive").c_str()) == row.enabled);
            CHECK(is_visible((name + "_active").c_str()) == row.enabled);
        }
        if (row.enabled) {
            CHECK(is_checked("nav_icon_controls_active") == row.controls_checked_active);
            CHECK(is_checked("nav_icon_controls_inactive") != row.controls_checked_active);
            CHECK(is_checked("nav_icon_filament_inactive"));
            CHECK_FALSE(is_checked("nav_icon_filament_active"));
        }
    }
}

// ui_button_create() writes a local height, which outranks any bound style, so
// the landscape edit buttons cap their inline height with max_height instead.
// Unclamped, the + button fills the whole nav strip (#1553).
TEST_CASE_METHOD(NavbarIconTestFixture, "Navbar: landscape edit buttons clamp to button_height",
                 "[navbar][ui_integration]") {
    REQUIRE(navbar_ != nullptr);

    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    ScopedSubjectInt restore_portrait(portrait);
    lv_subject_set_int(portrait, 0);

    const char* token = lv_xml_get_const(nullptr, "button_height");
    REQUIRE(token != nullptr);
    const int32_t button_height = std::atoi(token);
    REQUIRE(button_height > 0);

    // Hidden objects take no part in flex layout; edit mode is what shows them.
    lv_obj_t* add = lv_obj_find_by_name(navbar_, "nav_btn_edit_add");
    lv_obj_t* del = lv_obj_find_by_name(navbar_, "nav_btn_edit_delete_page");
    lv_obj_t* done = lv_obj_find_by_name(navbar_, "nav_btn_edit_done");
    REQUIRE(add != nullptr);
    REQUIRE(del != nullptr);
    REQUIRE(done != nullptr);
    lv_obj_set_hidden(add, false);
    lv_obj_set_hidden(del, false);
    lv_obj_set_hidden(done, false);
    lv_obj_update_layout(navbar_);

    const int32_t bar_h = lv_obj_get_height(navbar_);
    INFO("bar " << bar_h << ", button_height " << button_height << ", add "
                << lv_obj_get_height(add) << ", delete page " << lv_obj_get_height(del) << ", done "
                << lv_obj_get_height(done));

    // min_height is the touch-target floor and wins where button_height sits below it.
    for (lv_obj_t* btn : {add, del, done}) {
        const int32_t floor = lv_obj_get_style_min_height(btn, LV_PART_MAIN);
        REQUIRE(floor > 0);
        CHECK(lv_obj_get_height(btn) <= std::max(button_height, floor));
        CHECK(lv_obj_get_height(btn) < bar_h);
    }
}

// Edit mode takes the nav buttons off the bar (the edit buttons need their room
// at 480x272). The delete-page button lives there too, off the grid (#2023).
TEST_CASE_METHOD(NavbarIconTestFixture, "Navbar: edit mode swaps the nav buttons for edit buttons",
                 "[navbar][ui_integration][grid_edit][2023]") {
    REQUIRE(navbar_ != nullptr);
    ScopedSubjectInt restore_edit(&get_home_edit_mode_subject());
    ScopedSubjectInt restore_deletable(&get_home_edit_page_deletable_subject());

    struct Row {
        int edit_mode, deletable;
        bool delete_shown;
    };
    for (const Row& r : {Row{0, 0, false}, Row{0, 1, false}, Row{1, 0, false}, Row{1, 1, true}}) {
        CAPTURE(r.edit_mode, r.deletable);
        lv_subject_set_int(&get_home_edit_mode_subject(), r.edit_mode);
        lv_subject_set_int(&get_home_edit_page_deletable_subject(), r.deletable);
        for (const char* name : {"nav_btn_home", "nav_btn_controls", "nav_btn_filament",
                                 "nav_btn_settings", "nav_btn_advanced"}) {
            CAPTURE(name);
            CHECK(is_visible(name) == (r.edit_mode == 0));
        }
        CHECK(is_visible("nav_btn_edit_done") == (r.edit_mode == 1));
        CHECK(is_visible("nav_btn_edit_delete_page") == r.delete_shown);
    }
    CHECK(is_visible("nav_btn_edit_add"));
}

// Each nav button, as the XML binds it, switches to its own panel.
TEST_CASE_METHOD(NavbarIconTestFixture, "Navbar: tapping a nav button switches to its panel",
                 "[navbar][ui_integration]") {
    REQUIRE(navbar_ != nullptr);
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(test_screen());
    }
    auto& nav = NavigationManager::instance();
    nav.set_panels(panels.data());
    set_nav_buttons_enabled(true);
    // Controls and Filament need a connected printer with Klipper ready.
    lv_subject_t* conn = state().network_state().get_printer_connection_state_subject();
    lv_subject_t* klippy = state().network_state().get_klippy_state_subject();
    const int old_conn = lv_subject_get_int(conn);
    const int old_klippy = lv_subject_get_int(klippy);
    lv_subject_set_int(conn, 2);
    lv_subject_set_int(klippy, 0);
    nav.set_active(PanelId::Home);

    struct Tap {
        const char* button;
        PanelId panel;
    };
    for (const Tap& tap :
         {Tap{"nav_btn_settings", PanelId::Settings}, Tap{"nav_btn_filament", PanelId::Filament},
          Tap{"nav_btn_advanced", PanelId::Advanced}, Tap{"nav_btn_controls", PanelId::Controls},
          Tap{"nav_btn_home", PanelId::Home}}) {
        CAPTURE(tap.button);
        lv_obj_t* button = lv_obj_find_by_name(navbar_, tap.button);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(nav.get_active() == tap.panel);
    }
    lv_subject_set_int(conn, old_conn);
    lv_subject_set_int(klippy, old_klippy);
}

/**
 * @brief Test fixture for the app shell, built from ui_xml/app_layout.xml
 *
 * One component serves both orientations, so the shell's axis and the order it
 * places the nav bar in are bound styles rather than two files. Only the shell
 * root is instantiated here; the panel subtrees come with it.
 */
class AppShellTestFixture : public LVGLUITestFixture {
  public:
    AppShellTestFixture() {
        shell_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "app_layout", nullptr));
        if (shell_ == nullptr) {
            spdlog::error("[AppShellTestFixture] Failed to create app_layout!");
        }
    }

    ~AppShellTestFixture() override {
        if (shell_ != nullptr) {
            lv_obj_delete(shell_);
            shell_ = nullptr;
        }
    }

    lv_obj_t* shell_ = nullptr;
};

TEST_CASE_METHOD(AppShellTestFixture,
                 "App shell: the firmware activity banner shows what the printer is busy with",
                 "[navbar][ui_integration][firmware_activity]") {
    REQUIRE(shell_ != nullptr);
    lv_obj_t* banner = lv_obj_find_by_name(shell_, "firmware_activity_banner");
    REQUIRE(banner != nullptr);
    auto& print = get_printer_state().print_state();
    CHECK(lv_obj_is_hidden(banner));

    print.set_firmware_activity("Calibrating motor vibration compensation", true);
    CHECK_FALSE(lv_obj_is_hidden(banner));

    print.set_firmware_activity(nullptr, false);
    CHECK(lv_obj_is_hidden(banner));
}

TEST_CASE_METHOD(AppShellTestFixture, "App shell: the nav bar changes edges with ui_is_portrait",
                 "[navbar][ui_integration]") {
    REQUIRE(shell_ != nullptr);
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    ScopedSubjectInt restore_portrait(portrait);
    lv_obj_t* navbar = lv_obj_find_by_name(shell_, "navbar");
    lv_obj_t* content = lv_obj_find_by_name(shell_, "content_area");
    REQUIRE(navbar != nullptr);
    REQUIRE(content != nullptr);

    struct Rect {
        int32_t x, y, w, h;
    };
    auto rect = [](lv_obj_t* o) {
        return Rect{lv_obj_get_x(o), lv_obj_get_y(o), lv_obj_get_width(o), lv_obj_get_height(o)};
    };
    // Where each child lands tells a working shell from no layout, a row flow in
    // portrait (content starved to zero width) or a bar at the top.
    lv_subject_set_int(portrait, 0);
    lv_obj_update_layout(shell_);
    const Rect shell = rect(shell_), land_nav = rect(navbar), land = rect(content);
    lv_subject_set_int(portrait, 1);
    lv_obj_update_layout(shell_);
    const Rect port_nav = rect(navbar), port = rect(content);
    CAPTURE(shell.w, shell.h, land_nav.w, land.x, land.w, port_nav.y, port.w, port.h);

    // Landscape: strip on the leading edge, content filling the rest of the row.
    REQUIRE(land_nav.x == 0);
    REQUIRE(land_nav.y == 0);
    REQUIRE(land.y == 0);
    REQUIRE(land.x >= land_nav.x + land_nav.w);
    REQUIRE(land.x + land.w == shell.w);
    REQUIRE(land.h == shell.h);
    // Portrait: content on top, bar flush against the bottom edge.
    REQUIRE(port.x == 0);
    REQUIRE(port.y == 0);
    REQUIRE(port.w == shell.w);
    REQUIRE(port_nav.x == 0);
    REQUIRE(port_nav.y >= port.y + port.h);
    REQUIRE(port_nav.y + port_nav.h == shell.h);
}

/// IPanelLifecycle stand-in that counts its calls.
class MockPanelLifecycle : public IPanelLifecycle {
  public:
    void on_activate() override {
        activate_count_++;
    }
    void on_deactivate(DeactivateReason) override {
        deactivate_count_++;
    }
    const char* get_name() const override {
        return "MockPanel";
    }

    int activate_count_ = 0;
    int deactivate_count_ = 0;
};

// The navigation stack must never keep a pointer to a widget deleted behind its
// back: LV_EVENT_DELETE hooks scrub it.
class OverlayStackFixture : public NavbarIconTestFixture {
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

TEST_CASE_METHOD(OverlayStackFixture, "Out-of-band backdrop deletion scrubs overlay_backdrop_",
                 "[navigation][overlay][backdrop]") {
    auto& nav = NavigationManager::instance();
    MockPanelLifecycle mock_panel;
    push(mock_panel);
    lv_obj_t* backdrop = NavigationManagerTestAccess::overlay_backdrop(nav);
    REQUIRE(backdrop != nullptr);

    // A fixture destructor deleting the screen frees it with no go_back() involved.
    lv_obj_delete(backdrop);
    REQUIRE(NavigationManagerTestAccess::overlay_backdrop(nav) == nullptr);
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

// A deferred go_back() must know whether its panel is still on top, not merely
// somewhere in the stack (#1221).
TEST_CASE_METHOD(OverlayStackFixture, "is_panel_on_top distinguishes top from merely-in-stack",
                 "[navigation][overlay][1221]") {
    auto& nav = NavigationManager::instance();
    REQUIRE_FALSE(nav.is_panel_on_top(nullptr));
    REQUIRE(nav.is_panel_on_top(base_));

    MockPanelLifecycle mock_first, mock_second;
    lv_obj_t* first = push(mock_first);
    REQUIRE(nav.is_panel_on_top(first));
    REQUIRE_FALSE(nav.is_panel_on_top(base_));

    lv_obj_t* second = push(mock_second);
    REQUIRE(nav.is_panel_in_stack(first));
    REQUIRE_FALSE(nav.is_panel_on_top(first));
    REQUIRE(nav.is_panel_on_top(second));
}
