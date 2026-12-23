// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "frame_pacing.h"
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
}

TEST_CASE("a board redraws at the panel's rate while touched only where it has room",
          "[application][display][refresh_period]") {
    using helix::board::Board;
    const auto period = [](Board b, bool drm, uint32_t mhz, unsigned cores,
                           std::optional<uint32_t> forced = {}) {
        return helix::decide_frame_pacing({b, drm, mhz, cores, forced}).period_ms;
    };
    CHECK(period(Board::Generic, true, 60'000, 4) == 16);
    CHECK(period(Board::Generic, true, 68'350, 4) == 14);
    CHECK(period(Board::SnapmakerU1, true, 44'996, 4) == 22);
    CHECK(period(Board::Generic, true, 0, 4) == 0);
    CHECK(period(Board::Generic, false, 60'000, 4) == 0);
    CHECK(period(Board::Generic, true, 60'000, 2) == 0);
    for (Board b : {Board::K1, Board::K2, Board::Cc1, Board::Ad5m, Board::Ad5x, Board::Creator5}) {
        CHECK(period(b, true, 60'000, 4) == 0);
    }
    CHECK(period(Board::Generic, true, 60'000, 4, 0) == 0); // the environment wins both ways
    CHECK(period(Board::K1, false, 0, 2, 20) == 20);
}

TEST_CASE("a board rests when its usual frame is slow or a quarter come late",
          "[application][display][refresh_period]") {
    const auto rests = [](int slow, int late) {
        helix::RenderBudget budget;
        bool over = false;
        for (int i = 0; i < 64; ++i) {
            over = budget.add(i < slow ? 9'000 : 4'000, i < late ? 17'000 : 12'000, 16);
        }
        return over;
    };
    CHECK_FALSE(rests(31, 15));
    CHECK(rests(33, 0));
    CHECK(rests(0, 16)); // cheap frames, starved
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
