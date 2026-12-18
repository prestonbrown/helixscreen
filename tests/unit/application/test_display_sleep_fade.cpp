// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_sleep_fade.cpp
 * @brief The fade into sleep and out on wake: which style a board gets, and the brightness
 *        steps each style takes through sleep, wake and a wake that interrupts the fade out.
 *
 * Time is a counter the test advances 20 ms per step, calling the fade's tick directly in
 * place of LVGL's timer, so every written level has an exact timestamp.
 */

#include "backlight_backend.h"
#include "display_backend.h"
#include "display_fade.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "lvgl_test_fixture.h"
#include "test_helpers/display_manager_test_access.h"

#include <algorithm>
#include <memory>
#include <vector>

#include "../../catch_amalgamated.hpp"

using helix::select_sleep_fade;
using helix::SleepFadeInputs;
using helix::SleepFadeMode;

namespace {

constexpr uint32_t kStepMs = 20;

struct Write {
    uint32_t at_ms;
    int percent;
};

/// A backlight that logs every level it is given, with the test clock's time.
class LoggingBacklight : public BacklightBackend {
  public:
    LoggingBacklight(const uint32_t& clock, bool smooth, int start, int cap = 100)
        : m_clock(clock), m_smooth(smooth), m_cap(cap), level(start) {}

    bool set_brightness(int percent) override {
        percent = std::min(percent, m_cap);
        level = percent;
        writes.push_back({m_clock, percent});
        return true;
    }
    int get_brightness() const override {
        return level;
    }
    bool is_available() const override {
        return true;
    }
    const char* name() const override {
        return "Logging";
    }
    bool supports_dimming() const override {
        return true;
    }
    bool supports_smooth_fade() const override {
        return m_smooth;
    }

    int max_brightness() const override {
        return m_cap;
    }

    int level;
    std::vector<Write> writes;

  private:
    const uint32_t& m_clock;
    bool m_smooth;
    int m_cap;
};

class FakeScreenBackend : public DisplayBackend {
  public:
    explicit FakeScreenBackend(bool cheap) : m_cheap(cheap) {}
    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    DisplayBackendType type() const override {
        return DisplayBackendType::SDL;
    }
    const char* name() const override {
        return "FakeScreen";
    }
    bool is_available() const override {
        return true;
    }
    bool full_redraw_is_cheap() const override {
        return m_cheap;
    }

  private:
    bool m_cheap;
};

/// A manager with a logging backlight and a counted clock, fade on and animations on.
class FadeRig {
  public:
    FadeRig(bool smooth_backlight, bool cheap_redraw, bool animations = true,
            int backlight_cap = 100) {
        helix::DisplaySettingsManager::instance().set_animations_enabled(animations);
        helix::DisplaySettingsManager::instance().set_brightness(80);
        auto bl = std::make_unique<LoggingBacklight>(clock, smooth_backlight, 80, backlight_cap);
        backlight = bl.get();
        DisplayManagerTestAccess::set_backlight(mgr, std::move(bl));
        DisplayManagerTestAccess::set_backend(mgr,
                                              std::make_unique<FakeScreenBackend>(cheap_redraw));
        DisplayManagerTestAccess::enable_sleep_fade(mgr, [this] { return clock; });
        mgr.register_sleep_callback([this](bool sleeping) { callbacks.push_back(sleeping); });
    }
    ~FadeRig() {
        DisplayManagerTestAccess::set_display_sleeping(mgr, false);
        mgr.restore_display_on_shutdown();
        helix::DisplaySettingsManager::instance().set_animations_enabled(false);
    }

    /// Runs the fade tick every 20 ms until it ends or @p max_ms pass; returns elapsed ms.
    uint32_t run_fade(uint32_t max_ms = 2000) {
        const uint32_t began = clock;
        while (DisplayManagerTestAccess::is_fading(mgr) && clock - began < max_ms) {
            clock += kStepMs;
            DisplayManagerTestAccess::fade_step(mgr);
        }
        return clock - began;
    }

    void step(int n) {
        for (int i = 0; i < n; ++i) {
            clock += kStepMs;
            DisplayManagerTestAccess::fade_step(mgr);
        }
    }

    int overlay_opa() {
        lv_obj_t* overlay = DisplayManagerTestAccess::sleep_overlay(mgr);
        return overlay ? lv_obj_get_style_bg_opa(overlay, LV_PART_MAIN) : -1;
    }

    uint32_t clock = 1000;
    DisplayManager mgr;
    LoggingBacklight* backlight = nullptr;
    std::vector<bool> callbacks;
};

struct StepStats {
    int max_step = 0;
    int down = 0;
    int up = 0;
};

StepStats stats_from(const std::vector<Write>& writes, size_t from) {
    StepStats st;
    for (size_t i = std::max<size_t>(from, 1); i < writes.size(); ++i) {
        const int d = writes[i].percent - writes[i - 1].percent;
        st.max_step = std::max(st.max_step, std::abs(d));
        st.down += d < 0;
        st.up += d > 0;
    }
    return st;
}

} // namespace

// Which board fades how

TEST_CASE("sleep fade style comes from the backlight, the redraw cost and the animation setting",
          "[display][sleep][fade]") {
    SleepFadeInputs in;
    in.animations_enabled = true;
    in.backlight_has_levels = true;
    in.backlight_off_in_sleep = true;
    in.full_redraw_cheap = true;

    SECTION("a backlight with levels steps the backlight") {
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::BacklightLevels);
        in.full_redraw_cheap = false; // a slow framebuffer does not matter to a backlight
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::BacklightLevels);
    }
    SECTION("an on/off backlight fades an overlay where a full redraw is cheap") {
        in.backlight_has_levels = false;
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::Overlay);
    }
    SECTION("a kept-lit backlight leaves only the overlay to fade") {
        in.backlight_off_in_sleep = false;
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::Overlay);
    }
    SECTION("a slow framebuffer with no backlight levels switches instantly") {
        in.backlight_has_levels = false;
        in.full_redraw_cheap = false;
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::Instant);
    }
    SECTION("animations off is always instant") {
        in.animations_enabled = false;
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::Instant);
        in.backlight_has_levels = false;
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::Instant);
    }
    SECTION("a host that sleeps the panel itself is instant") {
        in.host_owns_sleep = true;
        REQUIRE(select_sleep_fade(in) == SleepFadeMode::Instant);
    }
}

TEST_CASE("a reversed fade continues from where the first one had got to",
          "[display][sleep][fade]") {
    helix::LevelFade fade;
    fade.start(80, 0, helix::kSleepFadeOutMs, false, 0);
    const double at_150 = fade.level(150);
    REQUIRE(at_150 > 0);
    REQUIRE(at_150 < 80);

    fade.retarget(80, helix::kSleepFadeInMs, true, 150, 80);
    REQUIRE(fade.level(150) == Catch::Approx(at_150));
    double prev = fade.level(150);
    for (uint32_t t = 170; t <= 150 + helix::kSleepFadeInMs; t += 20) {
        const double now = fade.level(t);
        REQUIRE(now >= prev);
        prev = now;
    }
    REQUIRE(fade.level(150 + helix::kSleepFadeInMs) == Catch::Approx(80));
}

// Backlight levels

TEST_CASE_METHOD(LVGLTestFixture,
                 "sleep steps the backlight down, then blanks, and wake steps it up",
                 "[display][sleep][fade]") {
    FadeRig rig(/*smooth=*/true, /*cheap=*/true);

    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    REQUIRE(rig.mgr.is_display_sleeping());
    REQUIRE(DisplayManagerTestAccess::is_fading(rig.mgr));
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(rig.mgr) == nullptr); // still showing
    REQUIRE(rig.callbacks.empty());                                       // not asleep yet

    const uint32_t out_ms = rig.run_fade();
    REQUIRE(out_ms >= 320);
    REQUIRE(out_ms <= 400);
    REQUIRE(rig.backlight->level == 0);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(rig.mgr) != nullptr); // dark now
    REQUIRE(rig.callbacks == std::vector<bool>{true});

    const StepStats out = stats_from(rig.backlight->writes, 0);
    INFO("fade out: max step " << out.max_step << ", " << rig.backlight->writes.size()
                               << " writes");
    REQUIRE(out.up == 0); // never a step back toward full brightness
    REQUIRE(out.max_step <= 6);
    REQUIRE(rig.backlight->writes.front().percent < 80);

    rig.backlight->writes.clear();
    rig.mgr.wake_display();
    REQUIRE_FALSE(rig.mgr.is_display_sleeping());
    // The first frame is drawn with the backlight still off: nothing lights it yet.
    REQUIRE(rig.backlight->level == 0);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(rig.mgr) == nullptr);

    const uint32_t in_ms = rig.run_fade();
    REQUIRE(in_ms >= 420);
    REQUIRE(in_ms <= 500);
    REQUIRE(rig.backlight->level == 80);
    const auto& w = rig.backlight->writes;
    for (size_t i = 0; i + 1 < w.size(); ++i) {
        REQUIRE(w[i].percent < 80); // no full-brightness frame before the end
    }
    const StepStats in = stats_from(w, 0);
    INFO("fade in: max step " << in.max_step << ", " << w.size() << " writes");
    REQUIRE(in.down == 0);
    REQUIRE(in.max_step <= 14);
    // Ease-out: the first step is the largest, the last the smallest.
    REQUIRE(w.front().percent - 0 > w.back().percent - w[w.size() - 2].percent);
    REQUIRE(rig.callbacks == (std::vector<bool>{true, false}));
}

TEST_CASE_METHOD(LVGLTestFixture, "a capped backlight's wake fade is still rising at mid-fade",
                 "[display][sleep][fade]") {
    FadeRig rig(/*smooth=*/true, /*cheap=*/true, /*animations=*/true, /*backlight_cap=*/40);

    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    rig.run_fade();
    REQUIRE(rig.backlight->level == 0);

    rig.backlight->writes.clear();
    rig.mgr.wake_display();
    rig.step(11); // about half of the 450 ms fade in
    INFO("level at mid-fade: " << rig.backlight->level);
    REQUIRE(rig.backlight->level > 0);
    REQUIRE(rig.backlight->level < 40);

    rig.run_fade();
    REQUIRE(rig.backlight->level == 40);
    const StepStats in = stats_from(rig.backlight->writes, 0);
    REQUIRE(in.down == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "a wake during the fade out reverses from the current level",
                 "[display][sleep][fade]") {
    FadeRig rig(/*smooth=*/true, /*cheap=*/true);
    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    rig.step(8); // 160 ms in
    const int at_wake = rig.backlight->level;
    REQUIRE(at_wake > 0);
    REQUIRE(at_wake < 80);
    const size_t before = rig.backlight->writes.size();

    rig.mgr.wake_display();
    REQUIRE_FALSE(rig.mgr.is_display_sleeping());
    REQUIRE(DisplayManagerTestAccess::is_fading(rig.mgr)); // still moving, upward now
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(rig.mgr) == nullptr);
    rig.run_fade();

    REQUIRE(rig.backlight->level == 80);
    const auto& w = rig.backlight->writes;
    // The first step after the wake continues from the level it was at: no jump down or up.
    REQUIRE(w[before].percent >= at_wake);
    REQUIRE(w[before].percent - at_wake <= 14);
    const StepStats back = stats_from(w, before);
    REQUIRE(back.down == 0);
    REQUIRE(back.max_step <= 14);
    REQUIRE(rig.callbacks.empty()); // it never finished falling asleep, so nobody was told
    REQUIRE_FALSE(DisplayManagerTestAccess::is_fading(rig.mgr));
}

TEST_CASE_METHOD(LVGLTestFixture, "a sleep during the fade in turns around from the current level",
                 "[display][sleep][fade]") {
    FadeRig rig(/*smooth=*/true, /*cheap=*/true);
    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    rig.run_fade();
    rig.mgr.wake_display();
    rig.step(10); // 200 ms into the fade in
    const int level = rig.backlight->level;
    REQUIRE(level > 0);
    REQUIRE(level < 80);
    const size_t before = rig.backlight->writes.size();

    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    rig.run_fade();
    REQUIRE(rig.backlight->level == 0);
    const auto& w = rig.backlight->writes;
    REQUIRE(w[before].percent <= level);
    REQUIRE(level - w[before].percent <= 10);
    REQUIRE(stats_from(w, before).up == 0);
}

// Overlay fallback

TEST_CASE_METHOD(LVGLTestFixture, "an on/off backlight fades a black overlay in and out",
                 "[display][sleep][fade]") {
    FadeRig rig(/*smooth=*/false, /*cheap=*/true);

    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    REQUIRE(DisplayManagerTestAccess::is_fading(rig.mgr));
    REQUIRE(rig.overlay_opa() == 0);     // starts clear over a visible screen
    REQUIRE(rig.backlight->level == 80); // the backlight is not touched mid-fade

    int prev = 0;
    int max_step = 0;
    while (DisplayManagerTestAccess::is_fading(rig.mgr)) {
        rig.step(1);
        const int opa = rig.overlay_opa();
        REQUIRE(opa >= prev);
        max_step = std::max(max_step, opa - prev);
        prev = opa;
        if (DisplayManagerTestAccess::is_fading(rig.mgr)) {
            REQUIRE(rig.backlight->level == 80);
        }
    }
    INFO("overlay fade out: max step " << max_step);
    REQUIRE(max_step <= 30);
    REQUIRE(rig.overlay_opa() == 255);
    REQUIRE(rig.backlight->level == 0); // the sleep then powers the backlight off

    rig.mgr.wake_display();
    // The first frame is drawn under a fully black overlay, with the backlight already up.
    REQUIRE(rig.overlay_opa() == 255);
    REQUIRE(rig.backlight->level == 80);
    prev = 255;
    while (DisplayManagerTestAccess::is_fading(rig.mgr)) {
        rig.step(1);
        const int opa = rig.overlay_opa();
        if (opa >= 0) {
            REQUIRE(opa <= prev);
            prev = opa;
        }
    }
    REQUIRE(rig.overlay_opa() == -1); // gone
    REQUIRE(rig.backlight->level == 80);
}

// Instant paths

TEST_CASE_METHOD(LVGLTestFixture, "with animations off sleep and wake switch at once",
                 "[display][sleep][fade]") {
    FadeRig rig(/*smooth=*/true, /*cheap=*/true, /*animations=*/false);

    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    REQUIRE_FALSE(DisplayManagerTestAccess::is_fading(rig.mgr));
    REQUIRE(rig.backlight->level == 0);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(rig.mgr) != nullptr);
    REQUIRE(rig.callbacks == std::vector<bool>{true});

    rig.mgr.wake_display();
    REQUIRE_FALSE(DisplayManagerTestAccess::is_fading(rig.mgr));
    REQUIRE(rig.backlight->level == 80);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(rig.mgr) == nullptr);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "a slow framebuffer with an on/off backlight switches at once even with animations on",
    "[display][sleep][fade]") {
    FadeRig rig(/*smooth=*/false, /*cheap=*/false);

    DisplayManagerTestAccess::enter_sleep(rig.mgr, 60);
    REQUIRE_FALSE(DisplayManagerTestAccess::is_fading(rig.mgr));
    REQUIRE(rig.overlay_opa() == 255);
    REQUIRE(rig.backlight->level == 0);

    rig.mgr.wake_display();
    REQUIRE_FALSE(DisplayManagerTestAccess::is_fading(rig.mgr));
    REQUIRE(rig.overlay_opa() == -1);
    REQUIRE(rig.backlight->level == 80);
}
