// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_color_picker_page.h"
#include "ui_fan_control_overlay.h"
#include "ui_nav_manager.h"
#include "ui_panel_motion.h"
#include "ui_utils.h"
#include "ui_widget_ref.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/kept_overlay_trees.h"
#include "../test_helpers/widget_in_tree.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "led/ui_led_control_overlay.h"
#include "overlay_base.h"
#include "printer_fan_state.h"
#include "printer_state.h"

#include <array>

#include "../catch_amalgamated.hpp"

using helix::PanelId;

// Overlay singletons own one widget tree, whichever caller opens them
//
// The fan and LED control overlays, and every panel opened through
// OverlayBase::show, hold ONE set of widget pointers. Several
// callers (home widgets, the Controls panel, print status, printer manager)
// open the same singleton, so a caller opening for the first time must get the
// tree that already exists: a second create() repoints the singleton at the
// new tree and leaves the first one pushed with nothing updating it.

class FanControlOverlayTestAccess {
  public:
    static lv_obj_t* fans_container(const FanControlOverlay& o) {
        return o.fans_container_;
    }
    static size_t dial_count(const FanControlOverlay& o) {
        return o.animated_fan_dials_.size();
    }
};

namespace {

/// Seed NavigationManager the way the app does: panel_stack_[0] holds the
/// active root panel, which push_overlay() reads beneath each overlay.
void seed_nav_panels(lv_obj_t* screen) {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels)
        p = lv_obj_create(screen);
    NavigationManager::instance().set_panels(panels.data());
}

void count_delete(lv_event_t* e) {
    ++(*static_cast<int*>(lv_event_get_user_data(e)));
}

bool is_descendant(lv_obj_t* obj, lv_obj_t* root) {
    for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        if (obj == root)
            return true;
    }
    return false;
}

/// Run the pushes' deferred work, then drop every overlay NavigationManager
/// tracks, so the tree can be deleted without a push still pending on it.
void close_all() {
    helix::ui::UpdateQueue::instance().drain();
    NavigationManager::instance().shutdown();
}

/// Start and end each case from fresh singletons: a tree left by an earlier
/// test would be reused on the wrong screen.
struct FreshOverlays {
    FreshOverlays() {
        reset();
    }
    ~FreshOverlays() {
        close_all();
        reset();
    }
    static void reset() {
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a fan overlay tree closed or deleted under the singleton is rebuilt on next open",
                 "[overlays][fan_control][overlay-root-reuse]") {
    const bool by_back = GENERATE(false, true);
    CAPTURE(by_back);
    FreshOverlays fresh;
    state().fan_state().init_fans({"fan", "fan_generic chamber"});
    seed_nav_panels(test_screen());

    auto& overlay = get_fan_control_overlay();
    lv_obj_t* first = helix::open_fan_control_overlay(test_screen());
    REQUIRE(first != nullptr);
    const size_t dials = FanControlOverlayTestAccess::dial_count(overlay);
    REQUIRE(dials > 0);

    if (by_back) {
        NavigationManager::instance().go_back();
        process_lvgl(600);
        helix::ui::UpdateQueue::instance().drain();
    } else {
        close_all();
        lv_obj_delete(first);
    }

    // The dials point into the deleted tree; they must be gone before anything
    // (the next open's repopulate included) touches them.
    REQUIRE(FanControlOverlayTestAccess::dial_count(overlay) == 0);
    CHECK(overlay.get_root() == nullptr);

    seed_nav_panels(test_screen());
    lv_obj_t* reopened = helix::open_fan_control_overlay(test_screen());
    REQUIRE(reopened != nullptr);
    CHECK(helix::test::widget_in_tree(reopened));
    CHECK(overlay.get_root() == reopened);
    lv_obj_t* container = FanControlOverlayTestAccess::fans_container(overlay);
    REQUIRE(container != nullptr);
    CHECK(is_descendant(container, reopened));
    CHECK(FanControlOverlayTestAccess::dial_count(overlay) == dials);
}

// A printer switch destroys the overlay singleton and frees its old tree on a
// later tick. The re-created singleton can be opened on a new root before
// then, so the old root's delete hook must leave the new tree alone.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "a printer switch frees the old fan overlay tree without touching the new one",
                 "[overlays][fan_control][switch][overlay-root-reuse]") {
    FreshOverlays fresh;
    state().fan_state().init_fans({"fan", "fan_generic chamber"});
    seed_nav_panels(test_screen());

    lv_obj_t* old_root = helix::open_fan_control_overlay(test_screen());
    REQUIRE(old_root != nullptr);
    int old_deletes = 0;
    lv_obj_add_event_cb(old_root, count_delete, LV_EVENT_DELETE, &old_deletes);

    close_all();
    helix::ui::destroy_static_panels();
    REQUIRE(old_deletes == 0);

    seed_nav_panels(test_screen());
    lv_obj_t* new_root = helix::open_fan_control_overlay(test_screen());
    REQUIRE(new_root != nullptr);
    REQUIRE(new_root != old_root);

    process_lvgl(100); // the old tree's deferred delete lands here
    REQUIRE(old_deletes == 1);

    auto& overlay = get_fan_control_overlay();
    CHECK(overlay.get_root() == new_root);
    CHECK(FanControlOverlayTestAccess::dial_count(overlay) > 0);
    CHECK(is_descendant(FanControlOverlayTestAccess::fans_container(overlay), new_root));
}

// A closed overlay keeps its tree while memory allows, and the next open pushes
// that tree unbuilt: what changed while it was closed must still show.

TEST_CASE_METHOD(LVGLUITestFixture, "a kept fan overlay shows a fan found while it was closed",
                 "[overlays][fan_control][overlay-root-reuse][overlay_retention]") {
    FreshOverlays fresh;
    helix::test::KeptOverlayTrees kept;
    state().fan_state().init_fans({"fan"});
    seed_nav_panels(test_screen());

    auto& overlay = get_fan_control_overlay();
    lv_obj_t* first = helix::open_fan_control_overlay(test_screen());
    REQUIRE(first != nullptr);
    process_lvgl(100);
    helix::ui::UpdateQueue::instance().drain();
    const size_t dials = FanControlOverlayTestAccess::dial_count(overlay);

    NavigationManager::instance().go_back();
    process_lvgl(600);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(overlay.get_root() == first);

    state().fan_state().init_fans({"fan", "fan_generic chamber"});
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(helix::open_fan_control_overlay(test_screen()) == first);
    process_lvgl(100);
    for (int i = 0; i < 3; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler();
    }
    CHECK(FanControlOverlayTestAccess::dial_count(overlay) == dials + 1);
}

// An overlay reopens after a hot-reload rebuild, and work queued across the
//        rebuild reaches the rebuilt root (prestonbrown/helixscreen#1729, #1983).
//
// rebuild_active_views() rebuilds closed overlays too and frees every old root.
// Navigation takes nullptr or a live widget, so an owner holds a handle.

namespace {

class CachedOverlay : public OverlayBase {
  public:
    void init_subjects() override {
        subjects_initialized_ = true;
    }

    lv_obj_t* create(lv_obj_t* parent) override {
        parent_screen_ = parent;
        overlay_root_ = lv_obj_create(parent);
        lv_obj_set_hidden(overlay_root_, true);
        return overlay_root_;
    }

    const char* get_name() const override {
        return "CachedOverlay";
    }
    // A closed overlay that keeps its tree is the one these rebuilds reach.
    bool destroy_on_close() const override {
        return false;
    }
};

class StaleCacheFixture : public LVGLUITestFixture {
  protected:
    lv_obj_t* base_ = nullptr;

    StaleCacheFixture() {
        base_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = base_;
        NavigationManager::instance().set_panels(panels);
    }

    ~StaleCacheFixture() override {
        lv_obj_delete(base_);
    }

    static void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain_until_empty();
            lv_timer_handler();
        }
    }

    /// Close the overlay, then rebuild everything as a hot reload does. The handle
    /// to the old root reads null; the owner's reads the rebuilt one.
    void close_and_rebuild(OverlayBase& overlay) {
        auto& nav = NavigationManager::instance();
        helix::ui::WeakWidget old_root(overlay.get_root());
        REQUIRE(nav.is_panel_on_top(old_root));
        nav.go_back();
        settle();
        REQUIRE_FALSE(nav.is_panel_in_stack(old_root));

        nav.rebuild_active_views();
        settle();
        REQUIRE(old_root.get() == nullptr);
        REQUIRE(overlay.get_root() != nullptr);
    }
};

} // namespace

// A rebuild lands between each queued operation and its drain.
TEST_CASE_METHOD(StaleCacheFixture, "Operations queued before a rebuild reach the rebuilt root",
                 "[1729][navigation][overlay][hot_reload]") {
    auto& nav = NavigationManager::instance();
    CachedOverlay overlay;
    overlay.init_subjects();
    lv_obj_t* old_root = overlay.create(test_screen());
    nav.register_overlay_instance(old_root, &overlay);

    SECTION("a push opens it") {
        nav.push_overlay(old_root);
        nav.rebuild_active_views();
        REQUIRE(overlay.get_root() != old_root);
        settle();

        CHECK(nav.is_panel_on_top(overlay.get_root()));
        nav.go_back();
        settle();
    }

    SECTION("a close pops it") {
        nav.push_overlay(old_root);
        settle();
        nav.close_overlay(old_root);
        nav.rebuild_active_views();
        REQUIRE(overlay.get_root() != old_root);
        settle();

        CHECK_FALSE(nav.is_panel_in_stack(overlay.get_root()));
    }

    SECTION("a cancelled push retires it, running its close callback") {
        int closes = 0;
        nav.register_overlay_close_callback(old_root, [&closes] { ++closes; });
        nav.push_overlay(old_root);
        nav.close_overlay(old_root);
        nav.rebuild_active_views();
        REQUIRE(overlay.get_root() != old_root);
        settle();

        CHECK(closes == 1);
        CHECK_FALSE(nav.is_panel_in_stack(overlay.get_root()));
    }
}

TEST_CASE_METHOD(StaleCacheFixture,
                 "A dead root's handle opens nothing, least of all a rebuilt overlay",
                 "[1729][navigation][overlay][hot_reload]") {
    auto& nav = NavigationManager::instance();
    CachedOverlay overlay;
    overlay.init_subjects();
    overlay.create(test_screen());
    nav.register_overlay_instance(overlay.get_root(), &overlay);
    nav.push_overlay(overlay.get_root());
    settle();
    close_and_rebuild(overlay);

    helix::ui::WidgetRef other(lv_obj_create(test_screen()));
    lv_obj_set_hidden(other, true);
    nav.register_overlay_instance(other, nullptr);

    SECTION("deleted with a push queued") {
        nav.push_overlay(other);
        lv_obj_delete(other);
    }
    SECTION("deleted, then pushed through the handle") {
        lv_obj_delete(other);
        nav.push_overlay(other);
    }
    settle();

    CHECK(other.get() == nullptr);
    CHECK_FALSE(nav.is_panel_in_stack(overlay.get_root()));
}
