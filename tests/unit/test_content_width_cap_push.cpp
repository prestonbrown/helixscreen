// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_content_width_cap_push.cpp
 * @brief The ultrawide content width cap written onto overlays and main panels
 *
 * The pure rule is covered by test_content_width_cap.cpp. These tests cover the
 * wiring: NavigationManager capping a pushed overlay through its right padding,
 * capping a main panel through max_width, honoring the opt-out declared on the
 * view class, and undoing the cap when the screen stops being ultrawide.
 */

#include "ui_dialog.h"
#include "ui_emergency_stop.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_panel_base.h"

#include "../test_fixtures.h"
#include "app_globals.h"
#include "connection_state.h"
#include "content_width_cap.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "panel_lifecycle.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "theme_manager.h"

#include <array>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int32_t kBasePadRight = 6;

class FakeOverlay : public IPanelLifecycle {
  public:
    explicit FakeOverlay(bool full_width) : full_width_(full_width) {}
    void on_activate() override {}
    void on_deactivate(DeactivateReason) override {}
    const char* get_name() const override {
        return "FakeOverlay";
    }
    bool uses_full_content_width() const override {
        return full_width_;
    }

  private:
    bool full_width_;
};

class FakePanel : public PanelBase {
  public:
    explicit FakePanel(bool full_width)
        : PanelBase(get_printer_state(), nullptr), full_width_(full_width) {}
    void init_subjects() override {}
    const char* get_name() const override {
        return "FakePanel";
    }
    const char* get_xml_component_name() const override {
        return "fake_panel";
    }
    bool uses_full_content_width() const override {
        return full_width_;
    }

  private:
    bool full_width_;
};

/// A 2560x320 screen (wider than kUncappedWidth, so the cap binds) with its layout constants, as
/// the resize handler leaves it.
// XMLTestFixture: the theme is up, as in the app; the nav bar binds its change subject.
class UltrawideFixture : public XMLTestFixture {
  public:
    UltrawideFixture() {
        // The chrome role lives in ui_xml/styles.xml; a test that runs before
        // anything registered that file gets the role alone.
        if (!cap_chrome_style()) {
            lv_xml_register_component_from_data(
                "styles", "<component><styles><style name=\"cap_chrome\"/></styles></component>");
        }
        REQUIRE(cap_chrome_style() != nullptr);
        theme_manager_register_responsive_spacing(lv_display_get_default());
        NavigationManager::instance().init();
        // The panels share a container beside the nav bar, as in the app.
        panel_container_ = lv_obj_create(lv_screen_active());
        lv_obj_set_size(panel_container_, lv_pct(100), lv_pct(100));
        lv_obj_set_style_pad_all(panel_container_, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(panel_container_, 0, LV_PART_MAIN);
        for (auto& p : root_panels_) {
            p = lv_obj_create(panel_container_);
            lv_obj_set_width(p, lv_pct(100));
        }
        NavigationManager::instance().set_panels(root_panels_.data());
        resize(2560, 320);
    }

    ~UltrawideFixture() override {
        // Constants only: the test's lifecycles are gone, so nothing re-applies.
        lv_display_t* disp = lv_display_get_default();
        lv_display_set_resolution(disp, kTestDisplayWidth, kTestDisplayHeight);
        theme_manager_refresh_layout_constants(disp);
        helix::ui::UpdateQueue::instance().drain();
        NavigationManager::instance().deinit_subjects();
    }

    /// What Application's resize handler does: new constants, then re-apply.
    static void resize(int32_t w, int32_t h) {
        lv_display_t* disp = lv_display_get_default();
        lv_display_set_resolution(disp, w, h);
        theme_manager_refresh_layout_constants(disp);
        NavigationManager::instance().reapply_overlay_widths();
        lv_obj_update_layout(lv_screen_active());
    }

    /// A child of @p parent at 100% width, carrying the chrome role if asked.
    static lv_obj_t* add_child(lv_obj_t* parent, bool chrome) {
        lv_obj_t* child = lv_obj_create(parent);
        lv_obj_set_width(child, lv_pct(100));
        if (chrome) {
            lv_obj_add_style(child, const_cast<lv_style_t*>(cap_chrome_style()), LV_PART_MAIN);
        }
        return child;
    }

    /// An overlay built the way overlay XML is: a flex column, pushed.
    static lv_obj_t* push(IPanelLifecycle& lifecycle, bool with_chrome = false) {
        lv_obj_t* w = lv_obj_create(lv_screen_active());
        lv_obj_set_height(w, lv_pct(100));
        lv_obj_set_align(w, LV_ALIGN_RIGHT_MID);
        lv_obj_set_style_border_width(w, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(w, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_right(w, kBasePadRight, LV_PART_MAIN);
        lv_obj_set_flex_flow(w, LV_FLEX_FLOW_COLUMN);
        if (with_chrome) {
            add_child(w, true);                   // header
            add_child(add_child(w, false), true); // content holding a nested header_bar
            add_child(w, true);                   // footer
        }
        auto& nav = NavigationManager::instance();
        nav.register_overlay_instance(w, &lifecycle);
        nav.push_overlay(w);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_update_layout(w);
        return w;
    }

    /// Connection loss on Controls clears the overlay stack, as in the app;
    /// then the cached @p w is pushed again. wire_events() installs the
    /// connection and E-stop observers, which need the printer-state and
    /// E-stop subjects up, as the app has them.
    static void lose_connection_and_repush(lv_obj_t* w, IPanelLifecycle& lifecycle) {
        auto& nav = NavigationManager::instance();
        auto& queue = helix::ui::UpdateQueue::instance();
        get_printer_state().init_subjects(false);
        EmergencyStopOverlay::instance().init_subjects();
        nav.wire_events(lv_obj_create(lv_screen_active()));
        lv_subject_t* conn =
            get_printer_state().network_state().get_printer_connection_state_subject();
        REQUIRE(conn != nullptr);
        for (auto state : {ConnectionState::DISCONNECTED, ConnectionState::CONNECTED}) {
            lv_subject_set_int(conn, static_cast<int>(state));
            queue.drain();
        }
        nav.set_active(PanelId::Controls);
        queue.drain();
        REQUIRE(nav.get_active() == PanelId::Controls);
        lv_subject_set_int(conn, static_cast<int>(ConnectionState::DISCONNECTED));
        queue.drain();
        REQUIRE(lv_obj_is_hidden(w));

        nav.register_overlay_instance(w, &lifecycle);
        nav.push_overlay(w);
        queue.drain();
        lv_obj_update_layout(w);
        EmergencyStopOverlay::instance().deinit_subjects();
        get_printer_state().deinit_subjects();
    }

    /// Where the cap holds a view of @p width, as the screen's constants have it.
    static int32_t cap_for(int32_t width) {
        return panel_content_width(width, read_const("content_max_width"));
    }

    static int32_t read_const(const char* name) {
        const char* s = lv_xml_get_const(nullptr, name);
        REQUIRE(s != nullptr);
        return std::atoi(s);
    }

    lv_obj_t* panel_container_ = nullptr;
    std::array<lv_obj_t*, kUiPanelCount> root_panels_{};
};

} // namespace

TEST_CASE_METHOD(UltrawideFixture, "An overlay on an ultrawide screen stops at the cap",
                 "[content-cap][overlay]") {
    REQUIRE(read_const("content_max_width") == 768);

    FakeOverlay lifecycle(/*full_width=*/false);
    lv_obj_t* w = push(lifecycle);

    // The root keeps its full opaque width and occludes the backdrop as before.
    const int32_t width = read_const("overlay_width_transient");
    const int32_t cap = cap_for(width);
    REQUIRE(width > cap);
    CHECK(lv_obj_get_width(w) == width);

    // Its content ends cap px from its leading edge, beside the nav bar; the
    // overflow sits empty on the right, on top of the padding it was built with.
    CHECK(lv_obj_get_style_pad_right(w, LV_PART_MAIN) == kBasePadRight + width - cap);
    lv_area_t box;
    lv_area_t content;
    lv_obj_get_coords(w, &box);
    lv_obj_get_content_coords(w, &content);
    CHECK(content.x2 + 1 - box.x1 == cap - kBasePadRight);

    // Back at 800x480 the cap no longer binds and the built padding returns.
    resize(kTestDisplayWidth, kTestDisplayHeight);
    CHECK(lv_obj_get_style_pad_right(w, LV_PART_MAIN) == kBasePadRight);
}

TEST_CASE_METHOD(UltrawideFixture, "Chrome spans the view while the content between is capped",
                 "[content-cap][overlay]") {
    FakeOverlay lifecycle(/*full_width=*/false);
    lv_obj_t* w = push(lifecycle, /*with_chrome=*/true);
    lv_obj_t* header = lv_obj_get_child(w, 0);
    lv_obj_t* content = lv_obj_get_child(w, 1);
    lv_obj_t* nested = lv_obj_get_child(content, 0);
    lv_obj_t* footer = lv_obj_get_child(w, 2);

    const int32_t width = lv_obj_get_width(w);
    const int32_t cap = cap_for(width);
    REQUIRE(width > cap);
    CHECK(lv_obj_get_width(content) == cap - kBasePadRight);
    // Header and footer run from the leading edge to the root's own padding.
    CHECK(lv_obj_get_width(header) == width - kBasePadRight);
    CHECK(lv_obj_get_width(footer) == width - kBasePadRight);
    CHECK(lv_obj_get_scroll_right(w) == 0);
    // Chrome inside the content (the print file detail's header) caps with it.
    CHECK(lv_obj_get_width(nested) == lv_obj_get_content_width(content));

    resize(kTestDisplayWidth, kTestDisplayHeight);
    CHECK(lv_obj_get_width(header) == lv_obj_get_width(content));
    CHECK(lv_obj_get_width(footer) == lv_obj_get_width(content));
}

TEST_CASE_METHOD(UltrawideFixture, "A cached overlay reopened after the stack is cleared caps once",
                 "[content-cap][overlay]") {
    FakeOverlay lifecycle(/*full_width=*/false);
    lv_obj_t* w = push(lifecycle, /*with_chrome=*/true);
    lv_obj_t* header = lv_obj_get_child(w, 0);
    const int32_t pad_right = lv_obj_get_style_pad_right(w, LV_PART_MAIN);
    const int32_t header_width = lv_obj_get_width(header);
    REQUIRE(pad_right > kBasePadRight);

    lose_connection_and_repush(w, lifecycle);

    CHECK(lv_obj_get_style_pad_right(w, LV_PART_MAIN) == pad_right);
    CHECK(lv_obj_get_width(header) == header_width);
}

TEST_CASE_METHOD(UltrawideFixture,
                 "An overlay marked unmanaged once stays unmanaged after a stack clear",
                 "[content-cap][overlay]") {
    // Marked once at creation, as the printer image tagger does.
    FakeOverlay lifecycle(/*full_width=*/false);
    lv_obj_t* w = lv_obj_create(lv_screen_active());
    lv_obj_set_width(w, 500);
    helix::nav::set_overlay_width_unmanaged(w);
    auto& nav = NavigationManager::instance();
    nav.register_overlay_instance(w, &lifecycle);
    nav.push_overlay(w);
    helix::ui::UpdateQueue::instance().drain();
    const int32_t pad_right = lv_obj_get_style_pad_right(w, LV_PART_MAIN);

    lose_connection_and_repush(w, lifecycle);

    CHECK(lv_obj_get_width(w) == 500);
    CHECK(lv_obj_get_style_pad_right(w, LV_PART_MAIN) == pad_right);
}

TEST_CASE_METHOD(UltrawideFixture, "Views that opt out keep the full width",
                 "[content-cap][overlay]") {
    FakeOverlay full_overlay(/*full_width=*/true);
    lv_obj_t* overlay = push(full_overlay);
    CHECK(lv_obj_get_style_pad_right(overlay, LV_PART_MAIN) == kBasePadRight);

    // The container caps or not with the shown panel's declaration.
    auto& nav = NavigationManager::instance();
    const PanelId shown = PanelId::Controls;
    lv_obj_t* panel = root_panels_[static_cast<int>(shown)];
    const int32_t full = lv_obj_get_width(panel_container_);
    FakePanel capped(/*full_width=*/false);
    nav.register_panel_instance(shown, &capped);
    nav.set_active(shown);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(lv_obj_is_hidden(panel));
    lv_obj_update_layout(lv_screen_active());
    CHECK(lv_obj_get_width(panel) == cap_for(full));

    FakePanel opted_out(/*full_width=*/true);
    nav.register_panel_instance(shown, &opted_out);
    lv_obj_update_layout(lv_screen_active());
    CHECK(lv_obj_get_width(panel) == full);

    nav.register_panel_instance(shown, nullptr);
}

namespace {

/// A full-screen panel container built with @p base_pad_right, laid out.
lv_obj_t* make_panel_container(int32_t base_pad_right) {
    lv_obj_t* c = lv_obj_create(lv_screen_active());
    lv_obj_set_size(c, lv_pct(100), lv_pct(100));
    lv_obj_set_style_pad_all(c, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(c, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_right(c, base_pad_right, LV_PART_MAIN);
    lv_obj_update_layout(c);
    return c;
}

/// A shown panel widget filling @p container.
lv_obj_t* make_panel_widget(lv_obj_t* container) {
    lv_obj_t* w = lv_obj_create(container);
    lv_obj_set_width(w, lv_pct(100));
    return w;
}

} // namespace

TEST_CASE_METHOD(UltrawideFixture, "A panel widget swapped into a shown slot carries the cap",
                 "[content-cap][panel]") {
    helix::ui::PanelRegistry registry;
    const int slot = static_cast<int>(PanelId::Controls);
    const bool opts_out = GENERATE(false, true);
    CAPTURE(opts_out);
    FakePanel panel(/*full_width=*/opts_out);
    registry.set_instance(slot, &panel);

    lv_obj_t* first_container = make_panel_container(kBasePadRight);
    registry.replace_widget(slot, make_panel_widget(first_container));

    // The panel rebuilds its widget into a fresh layout.
    constexpr int32_t kFreshPad = 10;
    lv_obj_t* fresh_container = make_panel_container(kFreshPad);
    const int32_t overflow =
        lv_obj_get_width(fresh_container) - cap_for(lv_obj_get_width(fresh_container));
    REQUIRE(overflow > 0);
    registry.replace_widget(slot, make_panel_widget(fresh_container));

    CHECK(lv_obj_get_style_pad_right(fresh_container, LV_PART_MAIN) ==
          kFreshPad + (opts_out ? 0 : overflow));
}

TEST_CASE_METHOD(UltrawideFixture, "A reset registry reads the container's padding afresh",
                 "[content-cap][panel]") {
    helix::ui::PanelRegistry registry;
    const int slot = static_cast<int>(PanelId::Controls);
    FakePanel panel(/*full_width=*/false);
    lv_obj_t* container = make_panel_container(kBasePadRight);
    const int32_t overflow = lv_obj_get_width(container) - cap_for(lv_obj_get_width(container));
    REQUIRE(overflow > 0);

    registry.set_instance(slot, &panel);
    registry.replace_widget(slot, make_panel_widget(container));
    REQUIRE(lv_obj_get_style_pad_right(container, LV_PART_MAIN) == kBasePadRight + overflow);

    // Rebuilt from scratch: the container's layout is written anew with another
    // padding, and the panels register again.
    registry.reset();
    constexpr int32_t kRebuiltPad = 10;
    lv_obj_clean(container);
    lv_obj_set_style_pad_right(container, kRebuiltPad, LV_PART_MAIN);
    registry.set_instance(slot, &panel);
    registry.replace_widget(slot, make_panel_widget(container));

    CHECK(lv_obj_get_style_pad_right(container, LV_PART_MAIN) == kRebuiltPad + overflow);
}

TEST_CASE_METHOD(UltrawideFixture,
                 "A dialog is capped on an ultrawide screen unless it caps itself",
                 "[content-cap][dialog-cap]") {
    ui_dialog_register();
    auto make = [](const char* max_width) {
        const char* attrs[] = {"width", "70%", "style_max_width", max_width, nullptr, nullptr};
        if (!max_width)
            attrs[2] = nullptr;
        auto* d = static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "ui_dialog", attrs));
        REQUIRE(d != nullptr);
        lv_obj_update_layout(lv_screen_active());
        return d;
    };

    // 70% of 1480 is 1036; the cap is 1.8 x 320.
    lv_obj_t* plain = make(nullptr);
    CHECK(lv_obj_get_width(plain) == dialog_max_width(320));
    // A dialog with its own, narrower cap keeps it.
    lv_obj_t* own = make("420");
    CHECK(lv_obj_get_width(own) == 420);
    lv_obj_delete(plain);
    lv_obj_delete(own);

    // On 800x480 the cap is above any dialog: 70% stays 560.
    resize(800, 480);
    lv_obj_t* standard = make(nullptr);
    CHECK(lv_obj_get_width(standard) == 560);
    lv_obj_delete(standard);
}

TEST_CASE_METHOD(UltrawideFixture, "A dialog's content shows in full when the screen has room",
                 "[dialog-fit]") {
    // A 1480x320 dialog: a scroll area capped at 100 holding 160 of content, and
    // a 50px button row under it.
    auto build = [](int32_t content_h, bool capped = true) {
        lv_obj_t* d = lv_obj_create(lv_screen_active());
        lv_obj_set_size(d, 500, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(d, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(d, 0, LV_PART_MAIN);
        lv_obj_set_flex_flow(d, LV_FLEX_FLOW_COLUMN);
        lv_obj_t* scroller = lv_obj_create(d);
        lv_obj_set_size(scroller, lv_pct(100), LV_SIZE_CONTENT);
        if (capped)
            lv_obj_set_style_max_height(scroller, 100, LV_PART_MAIN);
        lv_obj_set_style_pad_all(scroller, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(scroller, 0, LV_PART_MAIN);
        lv_obj_t* body = lv_obj_create(scroller);
        lv_obj_set_size(body, 10, content_h);
        lv_obj_t* buttons = lv_obj_create(d);
        lv_obj_set_size(buttons, lv_pct(100), 50);
        lv_obj_update_layout(lv_screen_active());
        return std::make_pair(d, scroller);
    };
    const int32_t avail = 320 - 2 * theme_manager_get_spacing("space_md");

    auto [fits, fits_scroller] = build(160);
    REQUIRE(lv_obj_get_height(fits_scroller) == 100);
    helix::ui::fit_dialog_to_screen(fits);
    CHECK(lv_obj_get_height(fits_scroller) == 160);
    CHECK(lv_obj_get_height(fits) <= avail);
    lv_obj_delete(fits);

    // Content far taller than the screen: the dialog stops at the margin and scrolls.
    auto [tall, tall_scroller] = build(1000);
    helix::ui::fit_dialog_to_screen(tall);
    CHECK(lv_obj_get_height(tall) == avail);
    CHECK(lv_obj_get_scroll_bottom(tall_scroller) > 0);
    lv_obj_delete(tall);

    // A dialog whose content declares no cap: its content scrolls, and the button
    // row under it stays on screen.
    auto [open, open_scroller] = build(1000, false);
    helix::ui::fit_dialog_to_screen(open);
    lv_obj_t* buttons = lv_obj_get_child(open, -1);
    lv_area_t a;
    lv_obj_get_coords(buttons, &a);
    CHECK(a.y2 < 320);
    CHECK(lv_obj_get_scroll_bottom(open_scroller) > 0);
    lv_obj_delete(open);
}
