// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/update_queue.h"
#include "lvgl_test_fixture.h"
#include "refresh_period_hold.h"
#include "refresh_timing_env.h"
#include "test_helpers/refresh_period_hold_test_access.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/update_queue_test_access.h"

#include <cstdlib>

#include "../../catch_amalgamated.hpp"

using helix::anim_timer_period;
using helix::default_refr_timer_period;
using helix::RefreshPeriodHold;
using helix::RefreshPeriodHoldTestAccess;
using helix::ScopedEnv;
using helix::ScopedTimerPeriods;

namespace {

void noop_read(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    data->state = LV_INDEV_STATE_RELEASED;
}

uint32_t read_timer_period(lv_indev_t* indev) {
    const lv_timer_t* t = lv_indev_get_read_timer(indev);
    return t ? t->period : 0;
}

/// An input device that exists for the life of the object.
struct ScopedIndev {
    lv_indev_t* indev;
    ScopedIndev() : indev(lv_indev_create()) {
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, noop_read);
    }
    ~ScopedIndev() {
        lv_indev_delete(indev);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "HELIX_REFR_PERIOD_SCOPE=all also paces every input read and the update queue",
                 "[application][display][refresh_period][update_queue]") {
    ScopedTimerPeriods restore;
    ScopedEnv period("HELIX_REFR_PERIOD_MS");
    ScopedEnv scope("HELIX_REFR_PERIOD_SCOPE");
    setenv("HELIX_REFR_PERIOD_MS", "20", 1);
    setenv("HELIX_REFR_PERIOD_SCOPE", "all", 1);
    ScopedIndev pointer;
    ScopedIndev second;

    helix::apply_refresh_timing(helix::refresh_timing_from_env());

    CHECK(default_refr_timer_period() == 20);
    CHECK(anim_timer_period() == 20);
    CHECK(read_timer_period(pointer.indev) == 20);
    CHECK(read_timer_period(second.indev) == 20);
    CHECK(helix::ui::UpdateQueueTestAccess::timer_period(helix::ui::UpdateQueue::instance()) == 20);
}

namespace {

/// Gives back the shared hold however the test exits; a release with none out does nothing.
struct ReleaseActiveHold {
    ~ReleaseActiveHold() {
        helix::active_refresh_period_hold().release();
    }
};

} // namespace

TEST_CASE_METHOD(
    LVGLTestFixture,
    "apply_refresh_timing keeps a held screensaver period and restores to the new global one",
    "[application][display][refresh_period]") {
    ScopedTimerPeriods restore;
    ScopedTimerPeriods::set(40, 45);
    RefreshPeriodHold& hold = helix::active_refresh_period_hold();
    ReleaseActiveHold release_on_exit;
    helix::RefreshTiming timing;
    timing.refr_period_ms = 20;
    timing.screensaver_refr_period_ms = 16;

    SECTION("on the display the hold changed") {
        helix::apply_refresh_timing(timing);
        hold.acquire();
        REQUIRE(default_refr_timer_period() == 16);

        helix::apply_refresh_timing(timing);
        CHECK(hold.is_held());
        CHECK(default_refr_timer_period() == 16);
        CHECK(anim_timer_period() == 16);

        hold.release();
        CHECK(default_refr_timer_period() == 20);
        CHECK(anim_timer_period() == 20);
    }

    SECTION("with no global period configured") {
        timing.refr_period_ms = 0;
        helix::apply_refresh_timing(timing);
        hold.acquire();
        REQUIRE(default_refr_timer_period() == 16);

        helix::apply_refresh_timing(timing);
        CHECK(default_refr_timer_period() == 16);
        CHECK(anim_timer_period() == 16);

        hold.release();
        CHECK(default_refr_timer_period() == 40);
        CHECK(anim_timer_period() == 45);
    }

    SECTION("after the display the hold changed was replaced") {
        lv_display_t* disp = lv_display_get_default();
        lv_display_t* replaced = lv_display_create(32, 32);
        REQUIRE(replaced != nullptr);
        lv_display_set_default(replaced);
        helix::apply_refresh_timing(timing);
        hold.acquire();
        const bool fast_on_replaced = lv_display_get_refr_timer(replaced)->period == 16;
        lv_display_set_default(disp);
        lv_display_delete(replaced);
        REQUIRE(fast_on_replaced);

        helix::apply_refresh_timing(timing);
        CHECK(default_refr_timer_period() == 16);
        CHECK(anim_timer_period() == 16);

        hold.release();
        CHECK(default_refr_timer_period() == 20);
        CHECK(anim_timer_period() == 20);
    }
}
