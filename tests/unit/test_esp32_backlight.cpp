// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_test_utils.h"

#include "config.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "firmware/helixscreen-esp32/components/helixapp/ledc_backlight.h"
#include "firmware/helixscreen-esp32/main/backlight_ramp.h"
#include "lvgl_test_fixture.h"
#include "test_helpers/display_manager_test_access.h"

#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

// TEST_MIRROR_OK: exercises the shipped ESP32 headers under firmware/helixscreen-esp32/
//                 unmodified. That is production firmware code; this gate only scans
//                 include/ and src/, so a firmware/ include reads to it as none.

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

TEST_CASE("the LEDC backlight hands the board the percent it is set to, clamped and capped",
          "[esp32][display][backlight][supply_guard]") {
    struct Row {
        int ceiling;
        std::vector<int> set;
        std::vector<int> board;
    };
    const Row rows[] = {
        {100, {30, 0, 150, -5}, {30, 0, 100, 0}},
        {40, {80, 25, 100}, {40, 25, 40}},
    };
    for (const Row& row : rows) {
        CAPTURE(row.ceiling);
        g_board_percent.clear();
        LedcBacklight backlight(record_board_percent, row.ceiling);
        REQUIRE(backlight.is_available());
        for (const int percent : row.set) {
            CHECK(backlight.set_brightness(percent));
        }
        CHECK(g_board_percent == row.board);
        CHECK(backlight.get_brightness() == row.board.back());
    }

    // Without a board setter there is no control.
    LedcBacklight none(nullptr);
    CHECK_FALSE(none.is_available());
    CHECK_FALSE(none.set_brightness(50));
    CHECK(none.get_brightness() == -1);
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

namespace {

// Ticks until the ramp reports nothing more to write, collecting each duty it writes.
std::vector<uint32_t> run_ticks(backlight_ramp& r) {
    std::vector<uint32_t> written;
    uint32_t duty = 0;
    for (unsigned i = 0; i < 2 * BACKLIGHT_RAMP_STEPS && backlight_ramp_tick(&r, &duty); ++i) {
        written.push_back(duty);
    }
    return written;
}

} // namespace

// A quarter of the 11-bit range, as board_display.c passes.
constexpr uint32_t kMinRise = 511;

TEST_CASE("lighting the backlight from off ramps up in steps to the level", "[esp32][backlight]") {
    backlight_ramp r{};
    const uint32_t first = backlight_ramp_set(&r, 1637, kMinRise);
    REQUIRE(r.ramping);
    CHECK(first == 164);

    const std::vector<uint32_t> steps = run_ticks(r);
    REQUIRE(steps.size() == BACKLIGHT_RAMP_STEPS - 1);
    CHECK(steps.front() == 328);
    CHECK(steps.back() == 1637);
    CHECK_FALSE(r.ramping);
}

TEST_CASE("a small rise and any fall are written at once", "[esp32][backlight]") {
    backlight_ramp r{};
    backlight_ramp_set(&r, 1637, kMinRise);
    run_ticks(r);
    REQUIRE(r.duty == 1637);

    CHECK(backlight_ramp_set(&r, 614, kMinRise) == 614);
    CHECK_FALSE(r.ramping);
    CHECK(backlight_ramp_set(&r, 1125, kMinRise) == 1125);
    CHECK_FALSE(r.ramping);
}

TEST_CASE("a level set mid-ramp is written at once and no later tick overwrites it",
          "[esp32][backlight]") {
    backlight_ramp r{};
    backlight_ramp_set(&r, 2047, kMinRise);
    uint32_t duty = 0;
    REQUIRE(backlight_ramp_tick(&r, &duty));

    // A dim, then a sleep, landing while the panel is still lighting.
    CHECK(backlight_ramp_set(&r, 614, kMinRise) == 614);
    CHECK(run_ticks(r).empty());
    CHECK(backlight_ramp_set(&r, 0, kMinRise) == 0);
    CHECK(run_ticks(r).empty());
    CHECK(r.duty == 0);
}
