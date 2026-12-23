// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav.h"
#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "layout_manager.h"
#include "lvgl/lvgl.h"
#include "overlay_class.h"
#include "panel_lifecycle.h"
#include "theme_manager.h"

#include <array>
#include <cstdlib>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Overlay width applied at push time (prestonbrown/helixscreen#1178)
//
// These tests cover the wiring: NavigationManager::push_overlay() resolving a
// class against the live stack and writing the width onto the widget.
//
// The behavior that matters and that a static XML attribute cannot provide:
// the same overlay widget pushed from two different places gets two different
// widths.

namespace {

/// Minimal lifecycle so push_overlay() sees a registered overlay. `destination`
/// mirrors what AmsPanel / PrintStatusPanel override to true.
class FakeOverlay : public IPanelLifecycle {
  public:
    explicit FakeOverlay(const char* name, bool destination = false)
        : name_(name), destination_(destination) {}

    void on_activate() override {}
    void on_deactivate(DeactivateReason) override {}
    const char* get_name() const override {
        return name_;
    }
    bool is_destination() const override {
        return destination_;
    }

  private:
    const char* name_;
    bool destination_;
};

class OverlayWidthFixture : public LVGLTestFixture {
  public:
    // LVGLTestFixture owns LVGL init, the display, and, critically, the
    // UpdateQueue lifecycle. push_overlay() defers its work through that queue,
    // so a fixture that does not initialise it silently never pushes anything.
    OverlayWidthFixture() {
        theme_manager_register_responsive_spacing(lv_display_get_default());
        NavigationManager::instance().init();

        // Production always has the active root panel at panel_stack_[0], and
        // push_overlay reads panel_stack_.back() to inherit from. Without
        // seeding it, the SECOND push still looks like the first and inherits
        // from the nav root instead of the overlay beneath it.
        for (int i = 0; i < kUiPanelCount; i++) {
            root_panels_[i] = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(root_panels_.data());
    }

    ~OverlayWidthFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        NavigationManager::instance().deinit_subjects();
    }

    /// Create an overlay widget, register it, push it, and drain the queue,
    /// push_overlay() defers its work through UpdateQueue.
    lv_obj_t* push(FakeOverlay& lifecycle) {
        lv_obj_t* w = lv_obj_create(lv_screen_active());
        push_existing(w, lifecycle);
        return w;
    }

    void push_existing(lv_obj_t* w, FakeOverlay& lifecycle) {
        auto& nav = NavigationManager::instance();
        nav.register_overlay_instance(w, &lifecycle);
        nav.push_overlay(w);
        helix::ui::UpdateQueue::instance().drain();
        // lv_obj_set_width() writes the style; lv_obj_get_width() reads the
        // COMPUTED coord, which only refreshes on a layout pass. Without this a
        // freshly created widget still reports LVGL's default 160.
        lv_obj_update_layout(w);
    }

    /// Pop one overlay and let the deferred teardown run.
    static void pop() {
        NavigationManager::instance().go_back();
        helix::ui::UpdateQueue::instance().drain();
    }

    std::array<lv_obj_t*, kUiPanelCount> root_panels_{};

    static int32_t screen_width() {
        return lv_display_get_horizontal_resolution(lv_display_get_default());
    }

    static int32_t expected_transient() {
        return read_const("overlay_width_transient");
    }
    static int32_t expected_destination() {
        return read_const("overlay_width_destination");
    }

    static int32_t read_const(const char* name) {
        const char* s = lv_xml_get_const(nullptr, name);
        REQUIRE(s != nullptr);
        return std::atoi(s);
    }
};

} // namespace

// Promotion travels with the panel, not the push site

TEST_CASE_METHOD(OverlayWidthFixture, "A promoted panel is a destination from any root",
                 "[overlay][width][1178]") {
    // AmsPanel is reachable from Home, the Printer Manager overlay, and the AMS
    // Overview. It must be full width from all of them, so the promotion lives
    // on the panel class rather than being repeated at each push site.
    for (PanelId root : {PanelId::Home, PanelId::Filament, PanelId::Advanced}) {
        NavigationManager::instance().set_active(root);

        FakeOverlay ams("ams_panel", /*destination=*/true);
        lv_obj_t* w = push(ams);
        // A drill-down (AMS > Edit Spool) carries no promotion of its own and inherits.
        FakeOverlay edit("ams_edit_overlay");
        lv_obj_t* child = push(edit);

        INFO("root=" << static_cast<int>(root));
        CHECK(lv_obj_get_width(w) == expected_destination());
        CHECK(lv_obj_get_width(child) == expected_destination());

        pop();
        pop();
    }
}

// Opting out of push-time width

TEST_CASE_METHOD(OverlayWidthFixture,
                 "nav::set_overlay_width_unmanaged exempts an overlay from push-time width",
                 "[navigation][nav_forwards]") {
    constexpr int32_t kCustomWidth = 123;
    FakeOverlay unmanaged_lifecycle("unmanaged_overlay");
    FakeOverlay managed_lifecycle("managed_overlay");
    lv_obj_t* unmanaged = lv_obj_create(lv_screen_active());
    lv_obj_t* managed = lv_obj_create(lv_screen_active());
    for (lv_obj_t* o : {unmanaged, managed}) {
        lv_obj_set_style_width(o, kCustomWidth, LV_PART_MAIN);
    }
    nav::set_overlay_width_unmanaged(unmanaged);

    push_existing(managed, managed_lifecycle);
    pop();
    push_existing(unmanaged, unmanaged_lifecycle);

    CHECK(lv_obj_get_style_width(unmanaged, LV_PART_MAIN) == kCustomWidth);
    CHECK(lv_obj_get_style_width(managed, LV_PART_MAIN) != kCustomWidth);
}

// Portrait overlays are top-anchored, stop above the nav bar, and slide on X
//
// This file covers the wiring: ui_set_overlay_geometry() writing height and alignment
// onto the widget in portrait, and leaving both alone in landscape.
//
// The landscape assertions are the zero-regression pin and matter most, 17
// overlay XML roots still author height="100%" align="right_mid" and that must
// continue to stand untouched.

namespace {

/// LVGLTestFixture owns the UpdateQueue lifecycle that push_overlay() defers through.
class OverlayGeometryFixture : public LVGLTestFixture {
  public:
    OverlayGeometryFixture() {
        theme_manager_register_responsive_spacing(lv_display_get_default());
        NavigationManager::instance().init();
        for (int i = 0; i < kUiPanelCount; i++) {
            root_panels_[i] = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(root_panels_.data());
    }

    ~OverlayGeometryFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        NavigationManager::instance().deinit_subjects();
    }

  private:
    std::array<lv_obj_t*, kUiPanelCount> root_panels_{};
};

} // namespace

TEST_CASE_METHOD(OverlayGeometryFixture, "Portrait overlays are top-anchored above the nav bar",
                 "[navigation][overlay-geometry][portrait]") {
    lv_display_set_resolution(lv_display_get_default(), 480, 800);
    lv_obj_t* w = lv_obj_create(lv_screen_active());
    ui_set_overlay_geometry(w, /*is_destination=*/true);
    lv_obj_update_layout(w);

    const char* nav = lv_xml_get_const(nullptr, "button_height_lg");
    CHECK(lv_obj_get_height(w) == 800 - (nav ? std::atoi(nav) : 70));
    CHECK(lv_obj_get_style_align(w, LV_PART_MAIN) == LV_ALIGN_TOP_MID);
}

TEST_CASE_METHOD(OverlayGeometryFixture, "Portrait overlays slide in and out on the X axis",
                 "[navigation][overlay-geometry][portrait]") {
    lv_display_set_resolution(lv_display_get_default(), 480, 800);
    REQUIRE(is_portrait_layout(detect_layout_type(lv_obj_get_width(lv_screen_active()),
                                                  lv_obj_get_height(lv_screen_active()))));

    auto& settings = DisplaySettingsManager::instance();
    const bool animations_were_enabled = settings.get_animations_enabled();
    settings.set_animations_enabled(true);

    lv_obj_t* w = lv_obj_create(lv_screen_active());
    lv_obj_set_size(w, 480, 688);
    lv_obj_set_align(w, LV_ALIGN_TOP_MID);
    lv_obj_update_layout(w);

    auto& nav = NavigationManager::instance();
    NavigationManagerTestAccess::animate_slide_in(nav, w);
    CHECK(lv_obj_get_style_translate_x(w, LV_PART_MAIN) == 480);
    CHECK(lv_obj_get_style_translate_y(w, LV_PART_MAIN) == 0);

    process_lvgl(500);
    CHECK(lv_obj_get_style_translate_x(w, LV_PART_MAIN) == 0);

    NavigationManagerTestAccess::animate_slide_out(nav, w);
    process_lvgl(100);
    CHECK(lv_obj_get_style_translate_x(w, LV_PART_MAIN) > 0);
    CHECK(lv_obj_get_style_translate_y(w, LV_PART_MAIN) == 0);

    // Deleting the widget mid-slide cancels its animations: no callback outlives it.
    lv_obj_delete(w);
    REQUIRE(lv_anim_get(w, nullptr) == nullptr);
    process_lvgl(500);
    settings.set_animations_enabled(animations_were_enabled);
}
