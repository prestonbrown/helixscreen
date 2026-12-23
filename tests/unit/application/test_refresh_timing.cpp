// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "refresh_timing_env.h"
#include "test_helpers/scoped_env.h"

#include <cstdlib>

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
