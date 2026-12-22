// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_overlay_base.cpp
 * @brief OverlayBase: deferred deletion (never a sync delete inside a queued callback) and
 *        the lazy create, register and push contract of show().
 */

#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_overlay_open_trace.h"
#include "ui_panel_common.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/invalidation_count.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "overlay_base.h"
#include "system/telemetry_manager.h"
#include "ui/ui_widget_helpers.h"

#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace {

/// Minimal concrete OverlayBase for testing the base class contract.
/// Exposes overlay_root_ write access and a test-only builder that bypasses
/// the usual XML factory path.
class TestOverlay : public OverlayBase {
  public:
    void init_subjects() override {
        subjects_initialized_ = true;
    }

    lv_obj_t* create(lv_obj_t* parent) override {
        overlay_root_ = lv_obj_create(parent);
        return overlay_root_;
    }

    const char* get_name() const override {
        return "TestOverlay";
    }

    lv_obj_t* raw_root() const {
        return overlay_root_;
    }

    bool on_ui_destroyed_called = false;

  protected:
    void on_ui_destroyed() override {
        on_ui_destroyed_called = true;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "destroy_overlay_ui inside an UpdateQueue callback defers the delete (#840)",
                 "[overlay_base][L081]") {
    auto overlay = std::make_unique<TestOverlay>();
    lv_obj_t* root = overlay->create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* cached = root;
    helix::ui::UpdateQueue::instance().queue(
        "test_destroy_overlay_in_batch",
        [&overlay, &cached]() { overlay->destroy_overlay_ui(cached); });
    REQUIRE_NOTHROW(helix::ui::UpdateQueue::instance().drain());

    // At once: both pointers null, and on_ui_destroyed() has let the derived class null its own.
    REQUIRE(cached == nullptr);
    REQUIRE(overlay->raw_root() == nullptr);
    REQUIRE(overlay->on_ui_destroyed_called);
    // The widget is not deleted inside the batch, which would corrupt LVGL's event list.
    REQUIRE(helix::test::widget_in_tree(root));
    REQUIRE(lv_obj_is_hidden(root));

    REQUIRE_NOTHROW(process_async_timers());
    REQUIRE_FALSE(helix::test::widget_in_tree(root));
}

// destroy_overlay_ui() names the overlay as the teardown's owner, so an overlay
// freed by the work its own teardown drains stops the teardown there: a
// contract breach, fatal under strict UI checks, logged and survived without.
TEST_CASE_METHOD(LVGLTestFixture, "destroy_overlay_ui stops when its drain frees the overlay",
                 "[overlay_base][overlay_teardown][drain_reentrancy]") {
    const bool strict = helix::ui::strict_ui_checks();
    helix::ui::set_strict_ui_checks(false);

    auto overlay = std::make_unique<TestOverlay>();
    lv_obj_t* const root = overlay->create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* cached = root;
    TestOverlay* const raw = overlay.get();
    helix::ui::UpdateQueue::instance().queue("test::free_overlay_in_teardown",
                                             [&overlay]() { overlay.reset(); });

    raw->destroy_overlay_ui(cached);

    // Stopped before the null-out, the free and the after hook.
    CHECK(cached == root);
    process_async_timers();
    CHECK(helix::test::widget_in_tree(root));

    helix::ui::set_strict_ui_checks(strict);
    lv_obj_delete(root);
}

// show(): the lazy create + register + push contract

namespace {

/// Counts every hook show() drives. xml_component() null means create() is
/// overridden with a plain lv_obj; non-null exercises the default create().
class ShowOverlay : public OverlayBase {
  public:
    explicit ShowOverlay(const char* component = nullptr, bool destroy = false)
        : component_(component), destroy_(destroy) {}

    void init_subjects() override {
        ++init_calls;
    }
    void register_callbacks() override {
        ++register_calls;
    }
    lv_obj_t* create(lv_obj_t* parent) override {
        ++create_calls;
        if (component_) {
            return OverlayBase::create(parent);
        }
        overlay_root_ = lv_obj_create(parent);
        lv_obj_set_hidden(overlay_root_, true);
        return overlay_root_;
    }
    const char* xml_component() const override {
        return component_;
    }
    bool destroy_on_close() const override {
        return destroy_;
    }
    const char* get_name() const override {
        return "ShowOverlay";
    }

    int init_calls = 0;
    int register_calls = 0;
    int create_calls = 0;
    int before_show_calls = 0;
    int ui_destroyed_calls = 0;

  protected:
    void before_show() override {
        ++before_show_calls;
    }
    void on_ui_destroyed() override {
        ++ui_destroyed_calls;
    }

  private:
    const char* component_;
    bool destroy_;
};

class ShowFixture : public LVGLUITestFixture {
  protected:
    lv_obj_t* base_ = nullptr;

    ShowFixture() {
        base_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(helix::PanelId::Home)] = base_;
        NavigationManager::instance().set_panels(panels);
    }

    ~ShowFixture() override {
        lv_obj_delete(base_);
    }

    static void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain_until_empty();
            lv_timer_handler();
        }
    }

    static void pop(OverlayBase& overlay) {
        auto& nav = NavigationManager::instance();
        REQUIRE(nav.is_panel_on_top(overlay.get_root()));
        nav.go_back();
        settle();
    }
};

} // namespace

TEST_CASE_METHOD(ShowFixture, "show() inits subjects once and creates once across shows",
                 "[overlay_base][overlay_show]") {
    ShowOverlay overlay;
    lv_obj_t* first = nullptr;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(overlay.show(test_screen()));
        settle();
        if (i == 0) {
            first = overlay.get_root();
        }
        CHECK(overlay.get_root() == first);
        CHECK(NavigationManager::instance().is_panel_on_top(first));
        pop(overlay);
    }
    CHECK(overlay.init_calls == 1);
    CHECK(overlay.are_subjects_initialized());
    CHECK(overlay.create_calls == 1);
    CHECK(overlay.register_calls == 1);
    CHECK(overlay.before_show_calls == 3);
    CHECK(helix::test::widget_in_tree(first));
}

TEST_CASE_METHOD(ShowFixture,
                 "show()'s close callback is a no-op once the object's lifetime has ended",
                 "[overlay_base][overlay_show]") {
    ShowOverlay overlay(nullptr, /*destroy=*/true);
    REQUIRE(overlay.show(test_screen()));
    settle();
    lv_obj_t* root = overlay.get_root();

    // What a printer switch does before destroying the object; the close
    // callback it registered is still pending on the root.
    overlay.cleanup();
    NavigationManager::instance().go_back();
    settle();
    process_async_timers();
    CHECK(overlay.ui_destroyed_calls == 0);
    CHECK(overlay.get_root() == root);
}

TEST_CASE_METHOD(ShowFixture, "the default create() builds xml_component() and survives rebuild()",
                 "[overlay_base][overlay_show]") {
    lv_xml_register_component_from_data(
        "test_overlay_show_component",
        "<component><view extends=\"lv_obj\"><lv_obj name=\"probe\"/></view></component>");
    ShowOverlay overlay("test_overlay_show_component");
    REQUIRE(overlay.show(test_screen()));
    settle();
    lv_obj_t* first = overlay.get_root();
    REQUIRE(first != nullptr);
    CHECK(helix::ui::find_required(first, "probe", "test") != nullptr);

    REQUIRE(overlay.rebuild());
    settle();
    CHECK(overlay.get_root() != first);
    CHECK(helix::ui::find_required(overlay.get_root(), "probe", "test") != nullptr);
    CHECK(NavigationManager::instance().is_panel_on_top(overlay.get_root()));
    pop(overlay);
}

namespace {

// A full-size root whose construction runs a layout pass: a dropdown with a
// selection positions its list, which reads a scroll offset and so updates
// the screen's layout before lv_xml_create() returns.
constexpr const char* kLayoutDuringCreate =
    "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\">"
    "<lv_dropdown options=\"a&#10;b&#10;c\" selected=\"2\"/>"
    "</view></component>";

} // namespace

TEST_CASE_METHOD(ShowFixture, "show() leaves the screen undrawn until the queued push shows it",
                 "[overlay_base][overlay_show][render]") {
    lv_xml_register_component_from_data("test_overlay_layout_during_create", kLayoutDuringCreate);
    settle();
    lv_refr_now(lv_display_get_default());

    // The component really does lay out mid-create: built visible, its whole
    // area is already queued for redraw by the time the caller could hide it.
    {
        helix::test::InvalidatedAreas meter(lv_display_get_default());
        lv_obj_t* visible = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "test_overlay_layout_during_create", nullptr));
        REQUIRE(visible != nullptr);
        CHECK(meter.pixels() >= lv_obj_get_width(visible) * lv_obj_get_height(visible));
        lv_obj_delete(visible);
    }
    lv_refr_now(lv_display_get_default());

    ShowOverlay overlay("test_overlay_layout_during_create");
    {
        // The frame between show() and the queued push would draw only this.
        helix::test::InvalidatedAreas meter(lv_display_get_default());
        REQUIRE(overlay.show(test_screen()));
        // Read before any layout pass: the build-time layout already sized it.
        CHECK(lv_obj_get_width(overlay.get_root()) == lv_obj_get_content_width(test_screen()));
        CHECK(lv_obj_get_height(overlay.get_root()) == lv_obj_get_content_height(test_screen()));
        lv_obj_update_layout(test_screen());
        CHECK(meter.pixels() == 0);
        CHECK(lv_obj_is_hidden(overlay.get_root()));
        CHECK(lv_obj_get_parent(overlay.get_root()) == test_screen());
    }
    settle();
    CHECK_FALSE(lv_obj_is_hidden(overlay.get_root()));
    CHECK(NavigationManager::instance().is_panel_on_top(overlay.get_root()));
    pop(overlay);
}

TEST_CASE_METHOD(ShowFixture,
                 "is_push_pending() and is_showing() follow an overlay from queued to gone",
                 "[overlay_base][overlay_show][nav]") {
    auto& nav = NavigationManager::instance();
    lv_obj_t* overlay = lv_obj_create(test_screen());
    lv_obj_set_hidden(overlay, true);
    helix::nav::register_overlay(overlay, nullptr);
    CHECK_FALSE(nav.is_push_pending(overlay));
    CHECK_FALSE(helix::nav::is_showing(overlay));
    CHECK_FALSE(helix::nav::is_showing(nullptr));

    helix::nav::push_overlay(overlay);
    // Queued: neither visible nor stacked, yet an open is under way.
    CHECK(nav.is_push_pending(overlay));
    CHECK_FALSE(nav.is_panel_in_stack(overlay));
    CHECK(helix::nav::is_showing(overlay));
    settle();
    CHECK_FALSE(nav.is_push_pending(overlay));
    CHECK(nav.is_panel_on_top(overlay));
    CHECK(helix::nav::is_showing(overlay));

    // Off the stack but still drawn: what a slide-out animation leaves until it ends.
    helix::nav::go_back();
    settle();
    REQUIRE_FALSE(helix::nav::is_in_stack(overlay));
    lv_obj_set_hidden(overlay, false);
    CHECK(helix::nav::is_showing(overlay));
    lv_obj_set_hidden(overlay, true);
    CHECK_FALSE(helix::nav::is_showing(overlay));

    // An owner's handle reads null once the widget is deleted.
    helix::nav::unregister_overlay(overlay);
    helix::ui::WidgetRef handle(overlay);
    lv_obj_delete(overlay);
    CHECK_FALSE(helix::nav::is_showing(handle));
}

TEST_CASE_METHOD(LVGLUITestFixture, "XML overlay roots yield a component telemetry id, never anon",
                 "[overlay_base][telemetry]") {
    // Overlays pushed with a null lifecycle (keypad, notification history,
    // theme preview, ...) and the detail views each yield an id of their own.
    // The keypad component names its own root "keypad_panel".
    struct Row {
        const char* component;
        const char* id;
    };
    for (const Row& row : {Row{"numeric_keypad_panel", "keypad_panel"},
                           Row{"notification_history_panel", "notification_history_panel"},
                           Row{"history_detail_overlay", "history_detail_overlay"},
                           Row{"print_file_detail", "print_file_detail"},
                           Row{"sound_preview_overlay", "sound_preview_overlay"},
                           Row{"theme_preview_overlay", "theme_preview_overlay"}}) {
        const char* component = row.component;
        lv_obj_t* root = helix::ui::create_xml_hidden(test_screen(), component);
        REQUIRE(root != nullptr);
        const std::string id = helix::overlay_telemetry_id(lv_obj_get_name(root), nullptr);
        CHECK(id == row.id);
        CHECK(id != "overlay_panel");
        CHECK(id != "anon");
        CHECK(id != "unnamed");
        CHECK(id != "detail_view_root");
    }
}
