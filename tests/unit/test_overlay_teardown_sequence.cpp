// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// helix::ui::teardown_overlay_ui(): the one teardown sequence every overlay shares (#1134).

#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "overlay_base.h"
#include "ui/ui_widget_helpers.h"

#include <memory>

#include "../catch_amalgamated.hpp"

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

using helix::ui::teardown_overlay_ui;
using helix::ui::TeardownDelete;
using helix::ui::TeardownHooks;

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
    // layer) until the async tick — never sync-deleted.
    CHECK(helix::test::widget_in_tree(raw));
    CHECK(lv_obj_get_parent(raw) == lv_layer_top());

    // after_delete runs after null-out but before the async free.
    CHECK(after_saw_live_tree);
    CHECK(after_saw_nulled_cached);

    process_async_timers();
    CHECK_FALSE(helix::test::widget_in_tree(raw));
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "teardown_overlay_ui: DetachSubtree detaches into a layout-less condemned container",
    "[overlay_teardown][1134]") {
    lv_obj_t* screen = lv_screen_active();
    lv_obj_t* parent = lv_obj_create(screen);
    helix::ui::WidgetRef root(lv_obj_create(parent));
    lv_obj_t* child = lv_obj_create(root);
    lv_obj_update_layout(screen);
    REQUIRE(lv_obj_get_child_count(parent) == 1);

    StubLifecycle lifecycle;
    NavigationManager::instance().register_overlay_instance(root, &lifecycle);
    NavigationManager::instance().register_overlay_close_callback(root, [] {});
    REQUIRE(NavigationManagerTestAccess::has_close_callback(NavigationManager::instance(), root));

    lv_obj_t* cached = root;
    lv_obj_t* raw = root;

    bool before_saw_attached_live_tree = false;
    CHECK(teardown_overlay_ui(
        root, "SubtreeCase", TeardownDelete::DetachSubtree, &cached, TeardownHooks::before([&] {
            // before_delete owns the moment while every pointer is still
            // valid AND the subtree is still attached — the AMS panels drop
            // their sidebar and context-menu sub-objects here.
            before_saw_attached_live_tree = helix::test::widget_in_tree(raw) &&
                                            helix::test::widget_in_tree(child) &&
                                            lv_obj_get_parent(raw) == parent;
        })));

    CHECK(root == nullptr);
    CHECK(cached == nullptr);
    CHECK(before_saw_attached_live_tree);

    // Both NavigationManager registrations are gone.
    CHECK(NavigationManagerTestAccess::lifecycle_of(NavigationManager::instance(), raw) == nullptr);
    CHECK_FALSE(
        NavigationManagerTestAccess::has_close_callback(NavigationManager::instance(), raw));

    // The #983 structural guarantee: the root left its original parent's
    // child list SYNCHRONOUSLY, so an ancestor relayout cannot iterate it.
    CHECK(lv_obj_get_child_count(parent) == 0);

    // ...but it sits in a hidden, layout-less condemned container, not the
    // top layer directly, and cannot drive a layout pass itself.
    CHECK(helix::test::widget_in_tree(raw));
    lv_obj_t* holder = lv_obj_get_parent(raw);
    CHECK(holder != lv_layer_top());
    CHECK(lv_obj_get_parent(holder) == lv_layer_top());
    CHECK(lv_obj_get_style_layout(raw, LV_PART_MAIN) == LV_LAYOUT_NONE);
    CHECK(lv_obj_is_hidden(holder));

    // Free is still deferred — no sync delete in a close callback (#776).
    process_async_timers();
    CHECK_FALSE(helix::test::widget_in_tree(raw));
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
