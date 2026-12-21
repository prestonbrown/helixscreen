// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_overlay_retention.cpp
 * @brief Closed overlays keep their tree within a memory budget
 *
 * Run with: ./build/bin/helix-tests "[overlay_retention]"
 */

#include "ui_nav.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "layout_manager.h"
#include "overlay_base.h"
#include "overlay_retention.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

using helix::MemoryInfo;
using helix::MemoryPressureLevel;
using helix::ui::OverlayRetention;
using helix::ui::OverlayRetentionBudget;
using helix::ui::RetainedTreeLru;

namespace {

MemoryInfo memory(std::size_t total_mb, std::size_t available_mb) {
    MemoryInfo mem;
    mem.total_kb = total_mb * 1024;
    mem.available_kb = available_mb * 1024;
    mem.free_kb = mem.available_kb;
    return mem;
}

} // namespace

TEST_CASE("overlay retention budget follows the RAM tier and memory pressure",
          "[overlay_retention]") {
    // The K2 Plus: 493 MB total, ~310 MB available.
    const MemoryInfo k2 = memory(493, 310);
    SECTION("a 512 MB board with room keeps trees") {
        const auto budget = helix::ui::overlay_retention_budget(k2, MemoryPressureLevel::none);
        CHECK(budget.allows_any());
        CHECK(budget.max_bytes >= 4u * 1024 * 1024);
    }
    SECTION("elevated pressure still keeps them") {
        CHECK(helix::ui::overlay_retention_budget(k2, MemoryPressureLevel::elevated).allows_any());
    }
    SECTION("warning pressure or worse keeps none") {
        CHECK_FALSE(
            helix::ui::overlay_retention_budget(k2, MemoryPressureLevel::warning).allows_any());
        CHECK_FALSE(
            helix::ui::overlay_retention_budget(k2, MemoryPressureLevel::critical).allows_any());
    }
    SECTION("low available memory keeps none") {
        CHECK_FALSE(helix::ui::overlay_retention_budget(memory(493, 40), MemoryPressureLevel::none)
                        .allows_any());
    }
    SECTION("boards below the good tier keep none") {
        CHECK_FALSE(helix::ui::overlay_retention_budget(memory(110, 60), MemoryPressureLevel::none)
                        .allows_any());
        CHECK_FALSE(helix::ui::overlay_retention_budget(memory(400, 300), MemoryPressureLevel::none)
                        .allows_any());
    }
    SECTION("a big board stops at the ceiling") {
        const auto pi =
            helix::ui::overlay_retention_budget(memory(8192, 7000), MemoryPressureLevel::none);
        CHECK(pi.max_bytes == 16u * 1024 * 1024);
    }
}

TEST_CASE("the kept-tree set drops the least recently closed to fit", "[overlay_retention]") {
    RetainedTreeLru lru;
    const OverlayRetentionBudget budget{1000, 3};
    int a = 0, b = 0, c = 0, d = 0;

    REQUIRE(lru.admit(&a, 400, budget).admitted);
    REQUIRE(lru.admit(&b, 400, budget).admitted);

    SECTION("bytes over the budget push out the oldest") {
        const auto r = lru.admit(&c, 400, budget);
        CHECK(r.admitted);
        REQUIRE(r.evicted.size() == 1);
        CHECK(r.evicted[0] == &a);
        CHECK(lru.contains(&b));
        CHECK(lru.bytes() == 800);
    }
    SECTION("a reclose refreshes a tree, so the other one is oldest") {
        REQUIRE(lru.admit(&a, 400, budget).admitted);
        const auto r = lru.admit(&c, 400, budget);
        REQUIRE(r.evicted.size() == 1);
        CHECK(r.evicted[0] == &b);
    }
    SECTION("the tree count is capped") {
        REQUIRE(lru.admit(&c, 100, budget).evicted.empty());
        const auto r = lru.admit(&d, 100, budget);
        REQUIRE(r.evicted.size() == 1);
        CHECK(r.evicted[0] == &a);
    }
    SECTION("a tree bigger than the budget is refused and evicts nothing") {
        const auto r = lru.admit(&c, 1001, budget);
        CHECK_FALSE(r.admitted);
        CHECK(r.evicted.empty());
        CHECK(lru.size() == 2);
    }
    SECTION("no budget refuses and keeps the set") {
        CHECK_FALSE(lru.admit(&c, 1, OverlayRetentionBudget{}).admitted);
    }
}

namespace {

class CountingOverlay : public OverlayBase {
  public:
    explicit CountingOverlay(int children = 0) : children_(children) {}

    lv_obj_t* create(lv_obj_t* parent) override {
        ++create_calls;
        overlay_root_ = lv_obj_create(parent);
        for (int i = 0; i < children_; ++i) {
            lv_obj_create(overlay_root_);
        }
        lv_obj_set_hidden(overlay_root_, true);
        return overlay_root_;
    }
    const char* get_name() const override {
        return "CountingOverlay";
    }
    void on_deactivating(DeactivateReason reason) override {
        ++deactivate_calls;
        OverlayBase::on_deactivating(reason);
    }

    int create_calls = 0;
    int deactivate_calls = 0;

  private:
    int children_;
};

/// An editor seeded per open: every open builds a fresh tree.
class PerOpenOverlay : public CountingOverlay {
  public:
    bool keep_tree_when_closed() const override {
        return false;
    }
};

OverlayRetentionBudget g_budget;
OverlayRetentionBudget test_budget() {
    return g_budget;
}

class RetentionFixture : public LVGLUITestFixture {
  protected:
    lv_obj_t* base_ = nullptr;

    RetentionFixture() {
        base_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(helix::PanelId::Home)] = base_;
        NavigationManager::instance().set_panels(panels);
        g_budget = OverlayRetentionBudget{1024 * 1024, 8};
        OverlayRetention::instance().set_budget_source(&test_budget);
        OverlayRetention::instance().enable();
    }

    ~RetentionFixture() override {
        OverlayRetention::instance().disable();
        OverlayRetention::instance().set_budget_source(nullptr);
        settle();
        process_async_timers();
        lv_obj_delete(base_);
    }

    static void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain_until_empty();
            lv_timer_handler();
        }
    }

    void open_and_close(OverlayBase& overlay) {
        REQUIRE(overlay.show(test_screen()));
        settle();
        auto& nav = NavigationManager::instance();
        REQUIRE(nav.is_panel_on_top(overlay.get_root()));
        nav.go_back();
        settle();
        process_async_timers();
    }
};

} // namespace

TEST_CASE_METHOD(RetentionFixture, "with memory to spare a reopened overlay is not rebuilt",
                 "[overlay_retention]") {
    CountingOverlay overlay;
    open_and_close(overlay);
    lv_obj_t* first = overlay.get_root();
    REQUIRE(first != nullptr);
    CHECK(helix::test::widget_in_tree(first));
    CHECK(OverlayRetention::instance().is_retained(&overlay));

    // Every close keeps it, not only the first.
    open_and_close(overlay);
    open_and_close(overlay);
    CHECK(overlay.create_calls == 1);
    CHECK(overlay.get_root() == first);
    CHECK(OverlayRetention::instance().is_retained(&overlay));
}

TEST_CASE_METHOD(RetentionFixture, "under memory pressure a closed overlay is freed and rebuilt",
                 "[overlay_retention]") {
    g_budget = OverlayRetentionBudget{};
    CountingOverlay overlay;
    open_and_close(overlay);
    CHECK(overlay.get_root() == nullptr);
    CHECK_FALSE(OverlayRetention::instance().is_retained(&overlay));

    open_and_close(overlay);
    CHECK(overlay.create_calls == 2);
}

TEST_CASE_METHOD(RetentionFixture, "pressure arriving later frees the trees already kept",
                 "[overlay_retention]") {
    CountingOverlay overlay;
    open_and_close(overlay);
    REQUIRE(overlay.get_root() != nullptr);

    CHECK(OverlayRetention::instance().release_all("test") == 1);
    settle();
    process_async_timers();
    CHECK(overlay.get_root() == nullptr);

    open_and_close(overlay);
    CHECK(overlay.create_calls == 2);
}

TEST_CASE_METHOD(RetentionFixture, "an overlay that opts out is rebuilt on every open",
                 "[overlay_retention]") {
    PerOpenOverlay overlay;
    open_and_close(overlay);
    CHECK(overlay.get_root() == nullptr);
    CHECK_FALSE(OverlayRetention::instance().is_retained(&overlay));
    open_and_close(overlay);
    CHECK(overlay.create_calls == 2);
    CHECK_FALSE(overlay.prebuild(test_screen()));
    CHECK(overlay.create_calls == 2);
}

TEST_CASE_METHOD(RetentionFixture, "a newer close pushes the oldest kept tree out",
                 "[overlay_retention]") {
    g_budget = OverlayRetentionBudget{1024 * 1024, 1};
    CountingOverlay older;
    CountingOverlay newer;
    open_and_close(older);
    REQUIRE(older.get_root() != nullptr);

    open_and_close(newer);
    CHECK(newer.get_root() != nullptr);
    CHECK(older.get_root() == nullptr);
}

TEST_CASE_METHOD(RetentionFixture, "a tree bigger than the budget is freed on close",
                 "[overlay_retention]") {
    g_budget = OverlayRetentionBudget{helix::ui::estimate_tree_bytes(10), 8};
    CountingOverlay small(5);
    CountingOverlay big(20);
    open_and_close(small);
    open_and_close(big);
    CHECK(small.get_root() != nullptr);
    CHECK(big.get_root() == nullptr);
}

TEST_CASE_METHOD(RetentionFixture, "a prebuilt overlay opens without a build",
                 "[overlay_retention][overlay_prewarm]") {
    CountingOverlay overlay;
    REQUIRE(overlay.prebuild(test_screen()));
    CHECK(overlay.create_calls == 1);
    CHECK(OverlayRetention::instance().is_retained(&overlay));

    open_and_close(overlay);
    CHECK(overlay.create_calls == 1);
}

TEST_CASE_METHOD(RetentionFixture, "under memory pressure the prebuild builds nothing",
                 "[overlay_retention][overlay_prewarm]") {
    g_budget = OverlayRetentionBudget{};
    CountingOverlay overlay;
    CHECK_FALSE(overlay.prebuild(test_screen()));
    CHECK(overlay.create_calls == 0);
    CHECK(overlay.get_root() == nullptr);
}

TEST_CASE_METHOD(RetentionFixture,
                 "a layout change frees a prebuilt tree and its first open builds at the new "
                 "layout",
                 "[overlay_retention][overlay_prewarm]") {
    CountingOverlay overlay;
    REQUIRE(overlay.prebuild(test_screen()));
    lv_obj_t* prebuilt = overlay.get_root();
    NavigationManager::instance().rebuild_for_layout_change(helix::LayoutChange::Restyle);
    settle();
    process_async_timers();
    CHECK(overlay.get_root() == nullptr);
    CHECK_FALSE(helix::test::widget_in_tree(prebuilt));
    CHECK_FALSE(OverlayRetention::instance().is_retained(&overlay));
    CHECK(overlay.create_calls == 1);

    open_and_close(overlay);
    CHECK(overlay.create_calls == 2);
}

TEST_CASE_METHOD(RetentionFixture, "a layout change never deactivates a closed kept overlay again",
                 "[overlay_retention]") {
    CountingOverlay overlay;
    open_and_close(overlay);
    REQUIRE(OverlayRetention::instance().is_retained(&overlay));
    const int deactivations = overlay.deactivate_calls;

    // A closed overlay's exit path (a re-park, heaters off) ran when it closed.
    NavigationManager::instance().rebuild_for_layout_change(helix::LayoutChange::Restyle);
    settle();
    process_async_timers();
    CHECK(overlay.deactivate_calls == deactivations);
    CHECK(overlay.get_root() == nullptr);

    open_and_close(overlay);
    CHECK(overlay.create_calls == 2);
}

TEST_CASE_METHOD(RetentionFixture, "an open queued before a kept tree is freed keeps that tree",
                 "[overlay_retention]") {
    CountingOverlay overlay;
    open_and_close(overlay);
    lv_obj_t* kept = overlay.get_root();
    REQUIRE(OverlayRetention::instance().is_retained(&overlay));

    // The release drains the queue first, and the open in it queues its push.
    bool shown = false;
    helix::ui::queue_update("test reopen",
                            [this, &overlay, &shown]() { shown = overlay.show(test_screen()); });
    OverlayRetention::instance().release_all("test");
    settle();
    process_async_timers();

    REQUIRE(shown);
    CHECK(overlay.get_root() == kept);
    CHECK(helix::test::widget_in_tree(kept));
    CHECK(NavigationManager::instance().is_panel_on_top(kept));
    CHECK(overlay.create_calls == 1);

    NavigationManager::instance().go_back();
    settle();
    process_async_timers();
}

TEST_CASE_METHOD(RetentionFixture, "a palette change frees the kept trees", "[overlay_retention]") {
    CountingOverlay overlay;
    open_and_close(overlay);
    REQUIRE(OverlayRetention::instance().is_retained(&overlay));

    SECTION("the same palette applied again keeps them") {
        theme_manager_notify_change();
        settle();
        process_async_timers();
        CHECK(overlay.get_root() != nullptr);
        CHECK(OverlayRetention::instance().is_retained(&overlay));
    }
    SECTION("another palette frees them, and the next open builds in it") {
        REQUIRE(theme_manager_supports_dark_mode());
        REQUIRE(theme_manager_supports_light_mode());
        theme_manager_toggle_dark_mode();
        settle();
        process_async_timers();
        const bool freed = overlay.get_root() == nullptr;
        theme_manager_toggle_dark_mode();
        settle();
        process_async_timers();
        CHECK(freed);
        open_and_close(overlay);
        CHECK(overlay.create_calls == 2);
    }
}

TEST_CASE_METHOD(RetentionFixture, "a tree open during a palette change is rebuilt after it closes",
                 "[overlay_retention]") {
    REQUIRE(theme_manager_supports_dark_mode());
    REQUIRE(theme_manager_supports_light_mode());
    CountingOverlay overlay;
    REQUIRE(overlay.show(test_screen()));
    settle();
    REQUIRE(NavigationManager::instance().is_panel_on_top(overlay.get_root()));

    theme_manager_toggle_dark_mode();
    settle();
    NavigationManager::instance().go_back();
    settle();
    process_async_timers();
    const bool kept = OverlayRetention::instance().is_retained(&overlay);

    open_and_close(overlay);
    const int builds = overlay.create_calls;
    theme_manager_toggle_dark_mode();
    settle();
    process_async_timers();
    CHECK_FALSE(kept);
    CHECK(builds == 2);
}
