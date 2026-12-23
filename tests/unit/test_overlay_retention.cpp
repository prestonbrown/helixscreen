// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav.h"
#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/kept_overlay_trees.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "layout_manager.h"
#include "overlay_base.h"
#include "overlay_prewarm.h"
#include "overlay_retention.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

using helix::MemoryInfo;
using helix::MemoryPressureLevel;
using helix::ui::kPrewarmIdleMs;
using helix::ui::OverlayPrewarm;
using helix::ui::OverlayRetention;
using helix::ui::OverlayRetentionBudget;
using helix::ui::PrewarmConditions;

// Closed overlays keep their tree within a memory budget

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

TEST_CASE_METHOD(RetentionFixture, "a layout change frees prebuilt and closed kept trees",
                 "[overlay_retention][overlay_prewarm]") {
    CountingOverlay prebuilt;
    CountingOverlay closed;
    REQUIRE(prebuilt.prebuild(test_screen()));
    open_and_close(closed);
    REQUIRE(OverlayRetention::instance().is_retained(&closed));
    lv_obj_t* prebuilt_tree = prebuilt.get_root();
    const int deactivations = closed.deactivate_calls;

    NavigationManager::instance().rebuild_for_layout_change(helix::LayoutChange::Restyle);
    settle();
    process_async_timers();
    CHECK(prebuilt.get_root() == nullptr);
    CHECK_FALSE(helix::test::widget_in_tree(prebuilt_tree));
    CHECK_FALSE(OverlayRetention::instance().is_retained(&prebuilt));
    CHECK(closed.get_root() == nullptr);
    // A closed overlay's exit path (a re-park, heaters off) ran when it closed.
    CHECK(closed.deactivate_calls == deactivations);

    // The next open of each builds at the new layout.
    open_and_close(prebuilt);
    CHECK(prebuilt.create_calls == 2);
    open_and_close(closed);
    CHECK(closed.create_calls == 2);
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

TEST_CASE_METHOD(RetentionFixture, "a palette change rebuilds kept and open trees",
                 "[overlay_retention]") {
    REQUIRE(theme_manager_supports_dark_mode());
    REQUIRE(theme_manager_supports_light_mode());
    CountingOverlay overlay;
    open_and_close(overlay);
    REQUIRE(OverlayRetention::instance().is_retained(&overlay));
    auto toggle = [] {
        theme_manager_toggle_dark_mode();
        settle();
        process_async_timers();
    };

    // The same palette applied again keeps the closed tree.
    theme_manager_notify_change();
    settle();
    process_async_timers();
    CHECK(overlay.get_root() != nullptr);
    CHECK(OverlayRetention::instance().is_retained(&overlay));

    // Another palette frees it, and the next open builds in that one.
    toggle();
    const bool freed = overlay.get_root() == nullptr;
    toggle();
    CHECK(freed);
    open_and_close(overlay);
    CHECK(overlay.create_calls == 2);

    // A tree open during the change is not kept when it closes.
    REQUIRE(overlay.show(test_screen()));
    settle();
    REQUIRE(NavigationManager::instance().is_panel_on_top(overlay.get_root()));
    theme_manager_toggle_dark_mode();
    settle();
    NavigationManager::instance().go_back();
    settle();
    process_async_timers();
    const bool kept = OverlayRetention::instance().is_retained(&overlay);
    const int before = overlay.create_calls;
    open_and_close(overlay);
    const int after = overlay.create_calls;
    toggle();
    CHECK_FALSE(kept);
    CHECK(after == before + 1);
}

// The idle prewarm builds one screen per quiet moment, never while busy

namespace {

PrewarmConditions quiet() {
    PrewarmConditions c;
    c.klippy_ready = true;
    c.printing = false;
    c.screen_busy = false;
    c.idle_ms = kPrewarmIdleMs;
    c.memory_allows = true;
    return c;
}

} // namespace

TEST_CASE("prewarm builds one queued screen per tick, in order", "[overlay_prewarm]") {
    auto& prewarm = OverlayPrewarm::instance();
    prewarm.stop();
    std::string built;
    prewarm.add("a", [&] { built += "a"; });
    prewarm.add("b", [&] { built += "b"; });

    auto printing = quiet();
    printing.printing = true;
    CHECK_FALSE(prewarm.tick(printing));
    auto pressure = quiet();
    pressure.memory_allows = false;
    CHECK_FALSE(prewarm.tick(pressure));
    CHECK(built.empty());
    CHECK(prewarm.pending() == 2);

    CHECK(prewarm.tick(quiet()));
    CHECK(built == "a");
    CHECK(prewarm.tick(quiet()));
    CHECK(built == "ab");
    CHECK_FALSE(prewarm.tick(quiet()));
    prewarm.stop();
}

TEST_CASE("a board that keeps no closed trees runs no prewarm", "[overlay_prewarm]") {
    SECTION("below the good RAM tier, retention is never possible") {
        helix::MemoryInfo small;
        small.total_kb = 110 * 1024;
        small.available_kb = small.free_kb = 60 * 1024;
        CHECK_FALSE(helix::ui::overlay_retention_possible(small));
        helix::MemoryInfo k2;
        k2.total_kb = 493 * 1024;
        k2.available_kb = k2.free_kb = 40 * 1024; // low now, but not for good
        CHECK(helix::ui::overlay_retention_possible(k2));
    }
    SECTION("start() with retention off drops the steps and polls nothing") {
        auto& prewarm = OverlayPrewarm::instance();
        prewarm.stop();
        REQUIRE_FALSE(helix::ui::OverlayRetention::instance().may_ever_retain());
        prewarm.add("a", [] {});
        prewarm.start();
        CHECK_FALSE(prewarm.polling());
        CHECK(prewarm.pending() == 0);
        prewarm.stop();
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a board that keeps closed trees polls for a quiet moment",
                 "[overlay_prewarm]") {
    helix::test::KeptOverlayTrees kept;
    auto& prewarm = OverlayPrewarm::instance();
    prewarm.stop();
    prewarm.add("a", [] {});
    prewarm.start();
    CHECK(prewarm.polling());
    CHECK(prewarm.pending() == 1);
    prewarm.stop();
    CHECK_FALSE(prewarm.polling());
}
