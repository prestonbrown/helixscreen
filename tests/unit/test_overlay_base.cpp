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
