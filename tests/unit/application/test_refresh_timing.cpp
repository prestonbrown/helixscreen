// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "refresh_timing_env.h"
#include "test_helpers/scoped_env.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "../../catch_amalgamated.hpp"

using helix::RefreshTiming;
using helix::ScopedEnv;

namespace {

constexpr const char* kRefrPeriod = "HELIX_REFR_PERIOD_MS";
constexpr const char* kRefrScope = "HELIX_REFR_PERIOD_SCOPE";
constexpr const char* kSaverPeriod = "HELIX_SCREENSAVER_REFR_PERIOD_MS";
constexpr const char* kLoopFloor = "HELIX_LOOP_MIN_SLEEP_MS";
constexpr const char* kEglVsync = "HELIX_EGL_VSYNC";
constexpr const char* kEglPartial = "HELIX_EGL_PARTIAL_UPLOAD";
constexpr const char* kEglXrgb = "HELIX_EGL_XRGB";

/// Restores every refresh-timing variable when the test ends, and starts from none set.
struct RefreshEnv {
    ScopedEnv period{kRefrPeriod};
    ScopedEnv scope{kRefrScope};
    ScopedEnv saver{kSaverPeriod};
    ScopedEnv floor{kLoopFloor};
    ScopedEnv vsync{kEglVsync};
    ScopedEnv partial{kEglPartial};
    ScopedEnv xrgb{kEglXrgb};

    RefreshEnv() {
        for (const char* name : {kRefrPeriod, kRefrScope, kSaverPeriod, kLoopFloor, kEglVsync,
                                 kEglPartial, kEglXrgb}) {
            unsetenv(name);
        }
    }
};

} // namespace

TEST_CASE("refresh timing defaults when nothing is set", "[application][display][refresh_period]") {
    RefreshEnv env;
    const RefreshTiming t = helix::refresh_timing_from_env();
    CHECK(t.refr_period_ms == 0);
    CHECK_FALSE(t.scope_all);
    CHECK(t.screensaver_refr_period_ms == 16);
    CHECK(t.loop_min_sleep_ms == 5);
    CHECK(t.screensaver_loop_min_sleep_ms == 1);
    CHECK(helix::egl_vsync_from_env());
    CHECK(helix::egl_partial_upload_from_env());
    CHECK(helix::egl_xrgb_from_env());

    // A default-constructed value carries the same defaults.
    const RefreshTiming defaults;
    CHECK(defaults.screensaver_refr_period_ms == t.screensaver_refr_period_ms);
    CHECK(defaults.screensaver_loop_min_sleep_ms == t.screensaver_loop_min_sleep_ms);
}

TEST_CASE("refresh timing reads each variable", "[application][display][refresh_period]") {
    RefreshEnv env;
    setenv(kRefrPeriod, "16", 1);
    setenv(kRefrScope, "all", 1);
    setenv(kSaverPeriod, "20", 1);
    setenv(kLoopFloor, "2", 1);
    setenv(kEglVsync, "1", 1);

    const RefreshTiming t = helix::refresh_timing_from_env();
    CHECK(t.refr_period_ms == 16);
    CHECK(t.scope_all);
    CHECK(t.screensaver_refr_period_ms == 20);
    CHECK(t.loop_min_sleep_ms == 2);
    CHECK(t.screensaver_loop_min_sleep_ms == 2);
    CHECK(helix::egl_vsync_from_env());

    SECTION("a display scope, vsync 0 and screensaver period 0 read as off") {
        setenv(kRefrScope, "display", 1);
        setenv(kEglVsync, "0", 1);
        setenv(kSaverPeriod, "0", 1);
        const RefreshTiming off = helix::refresh_timing_from_env();
        CHECK_FALSE(off.scope_all);
        CHECK_FALSE(helix::egl_vsync_from_env());
        CHECK(off.screensaver_refr_period_ms == 0);
    }
}

TEST_CASE("each millisecond variable accepts its range and rejects everything else",
          "[application][display][refresh_period]") {
    RefreshEnv env;
    using Field = uint32_t RefreshTiming::*;
    struct Row {
        const char* name;
        Field field;
        Field also; ///< a set floor applies everywhere, screensaver included
        std::vector<const char*> good;
        std::vector<const char*> bad;
    };
    const std::vector<const char*> period_good = {"8", "100"};
    const std::vector<const char*> period_bad = {"",     "7",   "101", "-16",
                                                 "16ms", "abc", " 16", "4294967312"};
    const Row rows[] = {
        {kRefrPeriod, &RefreshTiming::refr_period_ms, &RefreshTiming::refr_period_ms, period_good,
         period_bad},
        {kSaverPeriod, &RefreshTiming::screensaver_refr_period_ms,
         &RefreshTiming::screensaver_refr_period_ms, period_good, period_bad},
        {kLoopFloor,
         &RefreshTiming::loop_min_sleep_ms,
         &RefreshTiming::screensaver_loop_min_sleep_ms,
         {"1", "33"},
         {"", "0", "34", "-1", "5x", "fast"}},
    };
    const RefreshTiming defaults;
    for (const auto& row : rows) {
        CAPTURE(row.name);
        for (const char* value : row.good) {
            CAPTURE(value);
            setenv(row.name, value, 1);
            const RefreshTiming t = helix::refresh_timing_from_env();
            CHECK(t.*row.field == std::strtoul(value, nullptr, 10));
            CHECK(t.*row.also == std::strtoul(value, nullptr, 10));
        }
        for (const char* value : row.bad) {
            CAPTURE(value);
            setenv(row.name, value, 1);
            const RefreshTiming t = helix::refresh_timing_from_env();
            CHECK(t.*row.field == defaults.*row.field);
            CHECK(t.*row.also == defaults.*row.also);
        }
        unsetenv(row.name);
    }
}

TEST_CASE("unknown values keep the defaults, and only 0 turns an EGL switch off",
          "[application][display][refresh_period][egl_upload]") {
    RefreshEnv env;
    for (const char* bad : {"ALL", "everything", "", "1"}) {
        CAPTURE(bad);
        setenv(kRefrScope, bad, 1);
        CHECK_FALSE(helix::refresh_timing_from_env().scope_all);
    }

    struct Switch {
        const char* name;
        bool (*on)();
    };
    const Switch switches[] = {{kEglVsync, &helix::egl_vsync_from_env},
                               {kEglPartial, &helix::egl_partial_upload_from_env},
                               {kEglXrgb, &helix::egl_xrgb_from_env}};
    for (const auto& off : switches) {
        CAPTURE(off.name);
        setenv(off.name, "0", 1);
        for (const auto& other : switches) {
            CHECK(other.on() == (other.name != off.name));
        }
        for (const char* value : {"1", "yes", "true", "on", "2", "", " 0", "0 "}) {
            CAPTURE(value);
            setenv(off.name, value, 1);
            CHECK(off.on());
        }
        unsetenv(off.name);
    }
}

TEST_CASE("the main loop sleep is capped awake and asleep, and never below the floor",
          "[application][display][refresh_period]") {
    struct Row {
        uint32_t floor;       ///< 0 = the default
        uint32_t refr_period; ///< 0 = unset
        uint32_t wait;
        bool asleep;
        uint32_t sleep;
    };
    const Row rows[] = {
        {0, 0, 100, false, 33},
        {0, 0, 20, false, 20},
        {0, 0, 0, false, 5},
        {0, 0, 1000, true, 1000},
        {0, 0, 150, true, 150},
        {0, 0, 0, true, 5},
        {1, 0, 0, false, 1},
        {1, 0, 3, false, 3},
        {10, 0, 3, false, 10},
        {10, 0, 3, true, 10},
        // A period longer than 33 ms raises the awake cap; a shorter one leaves it, since
        // lv_timer_handler() already wakes the loop for a faster refresh timer.
        {0, 50, 100, false, 50},
        {0, 50, 40, false, 40},
        {0, 16, 100, false, 33},
        // Asleep, a second at most, so what the loop still polls (a remote screen viewer) is
        // noticed within about a second.
        {0, 100, 1000, true, 1000},
        {0, 100, 5000, true, 1000},
    };
    for (const auto& row : rows) {
        CAPTURE(row.floor, row.refr_period, row.wait, row.asleep);
        RefreshTiming t;
        if (row.floor) {
            t.loop_min_sleep_ms = row.floor;
        }
        t.refr_period_ms = row.refr_period;
        CHECK(helix::main_loop_sleep_ms(row.wait, row.asleep, t) == row.sleep);
    }
}

TEST_CASE("the update queue drains once a frame awake and slowly while the display sleeps",
          "[application][display][refresh_period]") {
    RefreshTiming t;
    CHECK(helix::update_queue_period_ms(false, t, 33) == 33);
    CHECK(helix::update_queue_period_ms(true, t, 33) == helix::kSleepingPeriodMs);

    // A global period that paces only the display leaves the queue at the default.
    t.refr_period_ms = 50;
    CHECK(helix::update_queue_period_ms(false, t, 33) == 33);

    // HELIX_REFR_PERIOD_SCOPE=all paces the queue too, awake; sleep still slows it.
    t.scope_all = true;
    CHECK(helix::update_queue_period_ms(false, t, 33) == 50);
    CHECK(helix::update_queue_period_ms(true, t, 33) == helix::kSleepingPeriodMs);

    // Sleep never speeds the queue up: an awake period slower than the sleeping one stays.
    t.scope_all = false;
    const uint32_t slow = helix::kSleepingPeriodMs + 100;
    CHECK(helix::update_queue_period_ms(true, t, slow) == slow);
}

TEST_CASE("an EGL switch reaches the driver unless it is 0, and reports a refusal",
          "[application][display][refresh_period][egl_upload]") {
    RefreshEnv env;
    int calls = 0;
    const auto accept = [&calls] {
        ++calls;
        return true;
    };
    const auto refuse = [&calls] {
        ++calls;
        return false;
    };

    CHECK(helix::apply_egl_switch_from_env(kEglPartial, accept) == helix::EglSwitch::On);
    CHECK(calls == 1);
    setenv(kEglPartial, "0", 1);
    CHECK(helix::apply_egl_switch_from_env(kEglPartial, accept) == helix::EglSwitch::Off);
    CHECK(calls == 1);
    setenv(kEglPartial, "on", 1);
    CHECK(helix::apply_egl_switch_from_env(kEglPartial, accept) == helix::EglSwitch::On);
    CHECK(calls == 2);

    setenv(kEglPartial, "1", 1);
    CHECK(helix::apply_egl_switch_from_env(kEglPartial, refuse) == helix::EglSwitch::Declined);
    CHECK(calls == 3);
}
