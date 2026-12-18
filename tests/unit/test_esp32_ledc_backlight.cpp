// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/ledc_backlight.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_ledc_backlight.cpp
 * @brief The K-Touch's PWM backlight under the shared sleep controller: it dims, goes
 *        dark on sleep and comes back at the user's brightness on a wake touch.
 */

#include "ui_test_utils.h"

#include "config.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "firmware/helixscreen-esp32/components/helixapp/ledc_backlight.h"
#include "lvgl_test_fixture.h"
#include "test_helpers/display_manager_test_access.h"

#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::DisplaySettingsManager;
using helix::LedcBacklight;

namespace {

// What the board's LEDC setter was handed, in order.
std::vector<int> g_board_percent;

void record_board_percent(uint8_t percent) {
    g_board_percent.push_back(percent);
}

int last_board_percent() {
    REQUIRE_FALSE(g_board_percent.empty());
    return g_board_percent.back();
}

} // namespace

TEST_CASE("the LEDC backlight hands the board the percent it is set to, clamped",
          "[esp32][display][backlight]") {
    g_board_percent.clear();
    LedcBacklight backlight(record_board_percent);
    REQUIRE(backlight.is_available());

    CHECK(backlight.set_brightness(30));
    CHECK(backlight.set_brightness(0));
    CHECK(backlight.set_brightness(150));
    CHECK(backlight.set_brightness(-5));
    CHECK(g_board_percent == std::vector<int>{30, 0, 100, 0});
    CHECK(backlight.get_brightness() == 0);
}

TEST_CASE("a capped LEDC backlight never hands the board more than its ceiling",
          "[esp32][display][backlight][supply_guard]") {
    g_board_percent.clear();
    LedcBacklight backlight(record_board_percent, 40);

    CHECK(backlight.set_brightness(80));
    CHECK(backlight.set_brightness(25));
    CHECK(backlight.set_brightness(100));
    CHECK(g_board_percent == std::vector<int>{40, 25, 40});
    CHECK(backlight.get_brightness() == 40);
}

TEST_CASE("without a board setter the LEDC backlight reports no control",
          "[esp32][display][backlight]") {
    LedcBacklight backlight(nullptr);
    CHECK_FALSE(backlight.is_available());
    CHECK_FALSE(backlight.set_brightness(50));
    CHECK(backlight.get_brightness() == -1);
}

namespace {

/// Screensaver off, so the idle path dims the backlight rather than starting a saver.
class LedcSleepFixture : public LVGLTestFixture {
  public:
    LedcSleepFixture() {
        // A wake from sleep ends in lv_refr_now(nullptr), which refreshes every display.
        ensure_displays_never_block_on_flush();
        helix::Config* config = helix::Config::get_instance();
        prev_screensaver_ = config->get<int>("/display/screensaver_type", 0);
        prev_dim_sec_ = config->get<int>("/display/dim_sec", 600);
        prev_sleep_sec_ = config->get<int>("/display/sleep_sec", 1800);
        configure_idle(0, 30, 60);
        g_board_percent.clear();
    }

    ~LedcSleepFixture() override {
        configure_idle(prev_screensaver_, prev_dim_sec_, prev_sleep_sec_);
    }

    void advance_idle(int ms) {
        while (ms > 0) {
            const int chunk = ms > 40 ? 40 : ms;
            process_lvgl(chunk);
            ms -= chunk;
        }
    }

  private:
    void configure_idle(int screensaver_type, int dim_sec, int sleep_sec) {
        helix::Config* config = helix::Config::get_instance();
        config->set<int>("/display/screensaver_type", screensaver_type);
        config->set<int>("/display/dim_sec", dim_sec);
        config->set<int>("/display/sleep_sec", sleep_sec);
        DisplaySettingsManager::instance().deinit_subjects();
        DisplaySettingsManager::instance().init_subjects();
    }

    int prev_screensaver_ = 0;
    int prev_dim_sec_ = 600;
    int prev_sleep_sec_ = 1800;
};

} // namespace

TEST_CASE_METHOD(LedcSleepFixture,
                 "the sleep controller dims, darkens and relights the LEDC backlight",
                 "[esp32][display][backlight][sleep]") {
    DisplayManager mgr;
    DisplayManagerTestAccess::set_backlight(mgr,
                                            std::make_unique<LedcBacklight>(record_board_percent));
    mgr.set_dim_timeout(1);

    lv_display_trigger_activity(nullptr);
    process_lvgl(1300);
    mgr.check_display_sleep();
    REQUIRE(mgr.is_display_dimmed());
    CHECK(last_board_percent() == 30);

    advance_idle(60000);
    mgr.check_display_sleep();
    REQUIRE(mgr.is_display_sleeping());
    CHECK(last_board_percent() == 0);

    // The firmware's pointer wrapper reports the wake touch here and hides it from LVGL.
    REQUIRE(mgr.note_wake_press(100, 100));
    mgr.check_display_sleep();
    CHECK_FALSE(mgr.is_display_sleeping());
    CHECK_FALSE(mgr.is_display_dimmed());
    CHECK(last_board_percent() == DisplaySettingsManager::instance().user_brightness());
    CHECK(last_board_percent() > 0);
}
