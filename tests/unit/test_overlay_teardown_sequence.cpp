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
