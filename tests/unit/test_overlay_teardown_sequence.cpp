// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_overlay_open_trace.h"
#include "ui_panel_calibration_pid.h"
#include "ui_panel_common.h"
#include "ui_panel_macros.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "misc/lv_timer_private.h" // timer_cb — assert the cancel neutered it
#include "overlay_base.h"
#include "system/telemetry_manager.h"
#include "ui/ui_widget_helpers.h"

#include <csignal>
#include <memory>
#include <sys/wait.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using helix::ui::teardown_overlay_ui;
using helix::ui::TeardownDelete;
using helix::ui::TeardownHooks;

// helix::ui::teardown_overlay_ui(): the one teardown sequence every overlay shares (#1134).

namespace {

class StubLifecycle : public IPanelLifecycle {
  public:
    void on_activate() override {}
    void on_deactivate(DeactivateReason) override {}
    const char* get_name() const override {
        return "StubOverlay";
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "teardown_overlay_ui: Deferred reparents to top layer, frees on async tick",
                 "[overlay_teardown][1134]") {
    lv_obj_t* screen = lv_screen_active();
    lv_obj_t* parent = lv_obj_create(screen);
    helix::ui::WidgetRef root(lv_obj_create(parent));
    lv_obj_t* child = lv_obj_create(root);

    StubLifecycle lifecycle;
    NavigationManager::instance().register_overlay_instance(root, &lifecycle);
    REQUIRE(NavigationManagerTestAccess::lifecycle_of(NavigationManager::instance(), root) ==
            &lifecycle);

    lv_obj_t* cached = root;
    lv_obj_t* raw = root;

    // Queued work runs inside the helper, while the tree is still alive.
    bool queued_saw_tree = false;
    helix::ui::queue_update([&] { queued_saw_tree = helix::test::widget_in_tree(raw); });

    bool after_saw_live_tree = false;
    bool after_saw_nulled_cached = false;
    CHECK(teardown_overlay_ui(root, "DeferredCase", TeardownDelete::Deferred, &cached,
                              TeardownHooks::after([&] {
                                  after_saw_live_tree = helix::test::widget_in_tree(raw) &&
                                                        helix::test::widget_in_tree(child);
                                  after_saw_nulled_cached = (cached == nullptr);
                              })));

    CHECK(queued_saw_tree);

    // Pointers null out immediately.
    CHECK(root == nullptr);
    CHECK(cached == nullptr);

    // Unregistered from NavigationManager.
    CHECK(NavigationManagerTestAccess::lifecycle_of(NavigationManager::instance(), raw) == nullptr);

    // Deferred contract: the tree is alive (hidden, reparented to the top
    // layer) until the async tick, never sync-deleted.
    CHECK(helix::test::widget_in_tree(raw));
    CHECK(lv_obj_get_parent(raw) == lv_layer_top());

    // after_delete runs after null-out but before the async free.
    CHECK(after_saw_live_tree);
    CHECK(after_saw_nulled_cached);

    process_async_timers();
    CHECK_FALSE(helix::test::widget_in_tree(raw));
}

// The teardown writes through `root` and runs the owner's hooks after its
// drain, so an owner freed by the drained work stops it: a contract breach,
// fatal under strict UI checks, logged and survived without them.
TEST_CASE_METHOD(LVGLTestFixture,
                 "teardown_overlay_ui: an owner freed by its own drain stops the teardown",
                 "[overlay_teardown][drain_reentrancy]") {
    const bool strict = helix::ui::strict_ui_checks();
    helix::ui::set_strict_ui_checks(false);

    auto owner = std::make_unique<helix::AsyncLifetimeGuard>();
    helix::ui::WidgetRef root(lv_obj_create(lv_screen_active()));
    lv_obj_t* const tree = root;
    int before_runs = 0;
    int after_runs = 0;
    TeardownHooks hooks{[&] { ++before_runs; }, [&] { ++after_runs; }};
    hooks.owner = owner->token();
    helix::ui::UpdateQueue::instance().queue("test::free_owner", [&owner]() { owner.reset(); });

    CHECK_FALSE(teardown_overlay_ui(root, "FreedOwner", TeardownDelete::Deferred, nullptr,
                                    std::move(hooks)));
    CHECK(before_runs == 0);
    CHECK(after_runs == 0);

    helix::ui::set_strict_ui_checks(strict);
    lv_obj_delete(tree);
}

// OverlayBase: deferred deletion (never a sync delete inside a queued callback) and
//        the lazy create, register and push contract of show().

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

// deinit_one() rather than deinit_all(): in a test binary the registry also holds entries from
// earlier fixtures, some capturing destroyed objects (see XMLTestFixture in test_fixtures.cpp).

TEST_CASE_METHOD(LVGLTestFixture, "Panel registry: subject deinit resurrects no destroyed panel",
                 "[shutdown][registry][panel-lifecycle]") {
    auto& panels = StaticPanelRegistry::instance();
    struct Row {
        const char* name;
        void (*boot)(); // lazily creates the panel and registers its subjects
    };
    const Row rows[] = {
        {"MacrosPanel", [] { get_global_macros_panel().init_subjects(); }},
        {"PIDCalibrationPanel", [] { get_global_pid_cal_panel().init_subjects(); }},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        panels.destroy_all(); // earlier tests may have left registrations
        row.boot();
        REQUIRE(panels.count() >= 1);
        // Shutdown destroys panels first, then runs the subject deinit callbacks.
        panels.destroy_all();
        REQUIRE(panels.count() == 0);
        REQUIRE(StaticSubjectRegistry::instance().deinit_one(row.name));
        // A callback reaching through the auto-creating getter builds a replacement panel,
        // which registers a destroy callback of its own.
        REQUIRE(panels.count() == 0);
    }
}

// A panel destroyed mid-calibration never runs stop_progress_tracking(), and
// StaticPanelRegistry::destroy_all() runs BEFORE lv_deinit(), so a live ETA tick
// would dispatch into a freed `this`. Same shape as the wizard's auto-probe timer
// (#1173); the destructor has to cancel it itself.
TEST_CASE_METHOD(LVGLTestFixture,
                 "Panel registry: PIDCalibrationPanel destructor cancels the ETA timer",
                 "[shutdown][registry][panel-lifecycle][timer][regression]") {
    auto panel = std::make_unique<PIDCalibrationPanel>();
    panel->arm_eta_timer_for_test();

    lv_timer_t* timer = panel->eta_timer_for_test();
    REQUIRE(timer != nullptr);
    REQUIRE(timer->timer_cb != nullptr);

    panel.reset();

    // Neutered, not deleted: lv_timer_cancel_safe() nulls the callback and lets
    // lv_timer_handler reap the timer on its next pass. Reading it here is safe
    // because the timer is LVGL-owned memory, not the panel's.
    REQUIRE(timer->timer_cb == nullptr);

    // A still-armed tick would dispatch into the freed panel here.
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLTestFixture, "Panel registry: destroy_all runs in reverse order",
                 "[shutdown][registry][panel-lifecycle]") {
    auto& registry = StaticPanelRegistry::instance();
    registry.destroy_all(); // Start clean

    std::vector<std::string> destruction_order;

    registry.register_destroy("PanelA",
                              [&destruction_order]() { destruction_order.push_back("A"); });
    registry.register_destroy("PanelB",
                              [&destruction_order]() { destruction_order.push_back("B"); });
    registry.register_destroy("PanelC",
                              [&destruction_order]() { destruction_order.push_back("C"); });

    registry.destroy_all();

    // Panels destroyed in reverse registration order (LIFO)
    REQUIRE(destruction_order.size() == 3);
    REQUIRE(destruction_order[0] == "C");
    REQUIRE(destruction_order[1] == "B");
    REQUIRE(destruction_order[2] == "A");
}

// The drain runs queued work, which can include a close callback that tears the same
// overlay down, and after it an open that builds a fresh tree into the same pointer. The
// inner teardown completes it: the outer call runs no hook again and leaves a new tree.
TEST_CASE_METHOD(LVGLTestFixture,
                 "teardown_overlay_ui: a teardown the drain completes is not repeated",
                 "[overlay_teardown][drain_reentrancy]") {
    for (const bool reopen : {false, true}) {
        CAPTURE(reopen);
        helix::ui::WidgetRef root(lv_obj_create(lv_screen_active()));
        lv_obj_t* fresh = nullptr;
        int before_runs = 0;
        int after_runs = 0;
        auto hooks = [&]() { return TeardownHooks{[&] { ++before_runs; }, [&] { ++after_runs; }}; };

        helix::ui::UpdateQueue::instance().queue("test::nested_overlay_teardown", [&]() {
            teardown_overlay_ui(root, "NestedCase", TeardownDelete::Deferred, nullptr, hooks());
            if (reopen) {
                fresh = lv_obj_create(lv_screen_active());
                root = fresh;
            }
        });
        CHECK_FALSE(
            teardown_overlay_ui(root, "NestedCase", TeardownDelete::Deferred, nullptr, hooks()));

        CHECK(before_runs == 1);
        CHECK(after_runs == 1);
        CHECK(root == fresh);
        process_async_timers();
        if (reopen) {
            CHECK(helix::test::widget_in_tree(fresh));
            lv_obj_delete(fresh);
        }
    }
}
