// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "screensaver.h"
#include "screensaver_registry.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// Screensaver Settings Tests

#if HELIX_ENABLE_SCREENSAVER

#include "ui_screensaver.h"

#include "../test_helpers/screensaver_test_access.h"

// ScreensaverManager Tests

TEST_CASE_METHOD(LVGLTestFixture, "every saver starts and stops through the manager",
                 "[screensaver]") {
    auto& mgr = ScreensaverManager::instance();
    REQUIRE_FALSE(mgr.is_active());
    mgr.stop(); // without a start
    mgr.start(ScreensaverType::OFF);
    REQUIRE_FALSE(mgr.is_active());

    for (int type = 1; type <= helix::ui::screensaver_last_type(); ++type) {
        CAPTURE(type);
        const auto children_before = lv_obj_get_child_count(lv_layer_top());
        mgr.start(static_cast<ScreensaverType>(type));
        CHECK(mgr.is_active());
        CHECK(lv_obj_get_child_count(lv_layer_top()) > children_before);
        mgr.start(static_cast<ScreensaverType>(type));
        CHECK(mgr.is_active());
        mgr.stop();
        mgr.stop();
        CHECK_FALSE(mgr.is_active());
    }
}

// Active screen hidden while a saver runs

#include "screen_hide_hold.h"

namespace {

bool is_hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

/// Stops the shared manager however the test exits, so a failed assertion cannot
/// leave a saver and its screen hold running into the next test.
struct StopSaverOnExit {
    ~StopSaverOnExit() {
        ScreensaverManager::instance().stop();
    }
};

} // namespace

namespace {

/// Counts the draw tasks `obj` itself adds to refreshes and snapshots, for as long as it lives.
class DrawTaskCounter {
  public:
    explicit DrawTaskCounter(lv_obj_t* obj) : obj_(obj) {
        lv_obj_set_send_draw_task_events(obj_, true);
        lv_obj_add_event_cb(obj_, on_task_added, LV_EVENT_DRAW_TASK_ADDED, this);
    }
    ~DrawTaskCounter() {
        if (helix::test::widget_in_tree(obj_)) {
            lv_obj_remove_event_cb_with_user_data(obj_, on_task_added, this);
            lv_obj_set_send_draw_task_events(obj_, false);
        }
    }
    DrawTaskCounter(const DrawTaskCounter&) = delete;
    DrawTaskCounter& operator=(const DrawTaskCounter&) = delete;

    int total = 0;

  private:
    static void on_task_added(lv_event_t* e) {
        static_cast<DrawTaskCounter*>(lv_event_get_user_data(e))->total++;
    }

    lv_obj_t* obj_;
};

} // namespace

// Refresh period while a saver runs

#include "../test_helpers/refresh_period_hold_test_access.h"
#include "../test_helpers/screensaver_manager_test_access.h"
#include "refresh_period_hold.h"
#include "screensaver_base.h"

namespace {

using helix::anim_timer_period;
using helix::default_refr_timer_period;

constexpr uint32_t kGlobalPeriodMs = 40;
// Unlike the 16 ms default, so the checks see the configured period reach each saver.
constexpr uint32_t kSaverPeriodMs = 20;

/// Period of the timer the manager's running saver ticks on.
uint32_t running_saver_timer_period(ScreensaverType type) {
    Screensaver* active =
        helix::ScreensaverManagerTestAccess::active(ScreensaverManager::instance());
    REQUIRE(active != nullptr);
    REQUIRE(active->type() == type);
    // Every registered saver runs on SaverBase.
    const lv_timer_t* timer =
        SaverTestAccess::timer(static_cast<const helix::ui::SaverBase&>(*active));
    REQUIRE(timer != nullptr);
    return timer->period;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a running screensaver ticks at HELIX_SCREENSAVER_REFR_PERIOD_MS until it stops",
                 "[screensaver][refresh_period]") {
    auto& mgr = ScreensaverManager::instance();
    SaverRefreshEnv env;
    StopSaverOnExit stop_on_exit;
    REQUIRE_FALSE(helix::active_refresh_period_hold().is_held());
    CHECK(default_refr_timer_period() == kGlobalPeriodMs);

    // Switching from one saver to the next keeps the period.
    for (ScreensaverType type : {ScreensaverType::FLYING_TOASTERS, ScreensaverType::STARFIELD,
                                 ScreensaverType::PIPES_3D}) {
        CAPTURE(static_cast<int>(type));
        mgr.start(type);
        REQUIRE(mgr.is_active());
        // A saver reads the configured period as it starts, as its level 0 frame period.
        CHECK(running_saver_timer_period(type) == kSaverPeriodMs);
        CHECK(default_refr_timer_period() == kSaverPeriodMs);
        CHECK(anim_timer_period() == kSaverPeriodMs);
    }

    // One stop gives back everything the three starts took.
    mgr.stop();
    CHECK_FALSE(helix::active_refresh_period_hold().is_held());
    CHECK(default_refr_timer_period() == kGlobalPeriodMs);
    CHECK(anim_timer_period() == kGlobalPeriodMs);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a screensaver that fails to start gives back the screen and the refresh period",
                 "[screensaver][screen_hide][refresh_period]") {
    auto& mgr = ScreensaverManager::instance();
    SaverRefreshEnv env;
    StopSaverOnExit stop_on_exit;
    REQUIRE_FALSE(helix::active_screen_hide_hold().is_held());
    REQUIRE_FALSE(helix::active_refresh_period_hold().is_held());

    // OFF stands for a type no saver is registered for.
    const ScreensaverType refusing =
        GENERATE(ScreensaverType::OFF, ScreensaverType::STARFIELD, ScreensaverType::PIPES_3D);
    CAPTURE(static_cast<int>(refusing));
    if (refusing == ScreensaverType::OFF) {
        mgr.start(ScreensaverType::FLYING_TOASTERS);
        REQUIRE(mgr.is_active());
        mgr.start(static_cast<ScreensaverType>(helix::ui::screensaver_last_type() + 1));
    } else {
        // Starfield and pipes refuse to start without a default display.
        lv_display_t* disp = lv_display_get_default();
        REQUIRE(disp != nullptr);
        lv_display_set_default(nullptr);
        mgr.start(refusing);
        lv_display_set_default(disp);
    }

    CHECK_FALSE(mgr.is_active());
    CHECK_FALSE(helix::active_screen_hide_hold().is_held());
    CHECK_FALSE(is_hidden(test_screen()));
    CHECK_FALSE(helix::active_refresh_period_hold().is_held());
    CHECK(default_refr_timer_period() == kGlobalPeriodMs);
    CHECK(anim_timer_period() == kGlobalPeriodMs);

    // Nothing was left behind: the next saver that does start gets both.
    mgr.start(ScreensaverType::FLYING_TOASTERS);
    REQUIRE(mgr.is_active());
    CHECK(is_hidden(test_screen()));
    CHECK(running_saver_timer_period(ScreensaverType::FLYING_TOASTERS) == kSaverPeriodMs);
    mgr.stop();
    CHECK_FALSE(is_hidden(test_screen()));
    CHECK(default_refr_timer_period() == kGlobalPeriodMs);
}

// BouncingPrinterScreensaver Tests

#include "screensaver_bounce.h"

// The motion is a pure function of elapsed time, so the parts that decide where
// the sprite is and whether it just hit something are testable without a display.

TEST_CASE("Bouncing printer: fold keeps travel inside the wall", "[screensaver][bounce_math]") {
    using helix::ui::screensaver::fold;
    struct Row {
        float travel, range, at;
    };
    const Row rows[] = {
        {0.0f, 400.0f, 0.0f},   {400.0f, 400.0f, 400.0f},  {600.0f, 400.0f, 200.0f},
        {800.0f, 400.0f, 0.0f}, {-100.0f, 400.0f, 100.0f}, {-500.0f, 400.0f, 300.0f},
        {123.0f, 0.0f, 0.0f},   {123.0f, -5.0f, 0.0f},
    };
    for (const Row& row : rows) {
        CAPTURE(row.travel, row.range);
        CHECK(fold(row.travel, row.range) == Catch::Approx(row.at).margin(0.001f));
    }
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "without HELIX_SCREENSAVER_REFR_PERIOD_MS the display refreshes at the saver's level period",
    "[screensaver][refresh_period]") {
    auto& mgr = ScreensaverManager::instance();
    SaverRefreshEnv env(std::nullopt);
    StopSaverOnExit stop_on_exit;
    REQUIRE_FALSE(helix::active_refresh_period_hold().is_held());

    mgr.start(ScreensaverType::PIPES_3D);
    REQUIRE(mgr.is_active());
    CHECK(default_refr_timer_period() == helix::ui::kSaverFastPeriod);
    CHECK(anim_timer_period() == helix::ui::kSaverFastPeriod);

    auto* pipes =
        static_cast<helix::ui::SaverBase*>(helix::ScreensaverManagerTestAccess::active(mgr));
    pipes->request_level(1);
    CHECK(running_saver_timer_period(ScreensaverType::PIPES_3D) == 33);
    CHECK(default_refr_timer_period() == 33);
    CHECK(anim_timer_period() == 33);

    mgr.stop();
    CHECK_FALSE(helix::active_refresh_period_hold().is_held());
    CHECK(default_refr_timer_period() == kGlobalPeriodMs);
    CHECK(anim_timer_period() == kGlobalPeriodMs);
}

TEST_CASE_METHOD(LVGLTestFixture, "toasters and the bouncing printer run 16 ms, then 33 ms",
                 "[screensaver][screensaver_motion]") {
    // Matches neither LVGL's default refresh period nor the level 0 period.
    ScopedRefreshPeriod refresh(20);
    ScopedGlobalRefreshHold clean_hold; // no configured period, so level 0 is 16 ms

    const auto check_ladder = [](auto& saver, size_t levels) {
        saver.start();
        REQUIRE(saver.is_active());
        REQUIRE(saver.level_count() == levels);
        CHECK(SaverTestAccess::timer(saver)->period == helix::ui::kSaverFastPeriod);
        for (size_t level = 1; level < levels; level++) {
            CAPTURE(level);
            saver.request_level(level);
            CHECK(saver.level() == level);
            CHECK(SaverTestAccess::timer(saver)->period == 33);
        }
        saver.stop();
    };

    FlyingToasterScreensaver toasters;
    check_ladder(toasters, 4);
    BouncingPrinterScreensaver bounce;
    check_ladder(bounce, 3);
}

#endif // HELIX_ENABLE_SCREENSAVER
