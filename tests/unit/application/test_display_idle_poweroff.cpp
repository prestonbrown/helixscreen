// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_idle_poweroff.cpp
 * @brief Two-stage idle on no-backlight devices, and the sleep mechanisms
 *
 * No DisplayManager singleton exists here, so DisplaySettingsManager sees a
 * no-backlight device. The mechanisms are driven through a fake DisplayBackend.
 */

#include "backlight_backend.h"
#include "config.h"
#include "core/update_queue.h"
#include "display/lv_display_private.h" // flush_cb access for the #1049 swap assertion
#include "display_backend.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "lvgl_test_fixture.h"
#include "misc/lv_timer_private.h" // read timer period
#include "refresh_period_hold.h"
#include "refresh_timing_env.h"
#include "screen_hide_hold.h"
#if HELIX_ENABLE_SCREENSAVER
#include "screensaver.h"
#endif
#include "splash_screen_manager.h"
#include "system/telemetry_manager.h"
#include "test_helpers/display_manager_test_access.h"
#include "test_helpers/refresh_period_hold_test_access.h"
#include "test_helpers/scoped_env.h"

#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

#include "../../catch_amalgamated.hpp"

using helix::DisplaySettingsManager;

namespace {

// Minimal fake backend that records power_off()/power_on() and blank/unblank
// calls so the idle-entry path can be asserted without real hardware.
class FakePowerOffBackend : public DisplayBackend {
  public:
    explicit FakePowerOffBackend(bool supports_power_off,
                                 DisplayBackendType type = DisplayBackendType::FBDEV)
        : m_supports(supports_power_off), m_type(type) {}

    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    DisplayBackendType type() const override {
        return m_type;
    }
    const char* name() const override {
        return "FakePowerOff";
    }
    bool is_available() const override {
        return true;
    }

    bool supports_power_off() const override {
        return m_supports;
    }
    bool power_off() override {
        ++power_off_calls;
        return m_supports;
    }
    bool power_on() override {
        ++power_on_calls;
        return m_supports;
    }

    bool blank_display() override {
        ++blank_calls;
        return true;
    }
    bool unblank_display() override {
        ++unblank_calls;
        return true;
    }

    void request_full_upload() override {
        ++full_upload_requests;
    }

    int power_off_calls = 0;
    int power_on_calls = 0;
    int blank_calls = 0;
    int unblank_calls = 0;
    int full_upload_requests = 0;

  private:
    bool m_supports;
    DisplayBackendType m_type;
};

// Fake controllable backlight (e.g. the Snapmaker U1's Sysfs pwm-backlight):
// is_available() == true, set_brightness(0) cleanly turns the panel off.
class FakeBacklight : public BacklightBackend {
  public:
    explicit FakeBacklight(bool available) : m_available(available) {}

    bool set_brightness(int percent) override {
        last_brightness = percent;
        return m_available;
    }
    int get_brightness() const override {
        return m_available ? last_brightness : -1;
    }
    bool is_available() const override {
        return m_available;
    }
    const char* name() const override {
        return "FakeBacklight";
    }

    int last_brightness = 100;

  private:
    bool m_available;
};

// The headless fixture display has no flush_cb; this one stands in for the real
// page-flip so a swap can be seen.
void test_sentinel_flush_cb(lv_display_t* disp, const lv_area_t* /*area*/, uint8_t* /*px*/) {
    lv_display_flush_ready(disp);
}

/// Sleep by the software overlay: a backend that can neither blank nor power off.
void use_overlay_sleep(DisplayManager& mgr) {
    DisplayManagerTestAccess::set_backend(
        mgr, std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/false));
    DisplayManagerTestAccess::set_use_hardware_blank(mgr, false);
    DisplayManagerTestAccess::set_use_power_off(mgr, false);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a screensaver keeps Sleep at or above Dim on a no-backlight device",
                 "[application][display][sleep][screensaver][1049]") {
    struct Row {
        const char* name;
        int saver, dim, sleep;  // as persisted
        int set_sleep, set_dim; // then chosen by the user; 0: not touched
        int want_dim, want_sleep;
    };
    const Row rows[] = {
        {"a short sleep is raised to dim", 1, 600, 600, 60, 0, 600, 600},
        // No screensaver either: a short sleep is legitimate (binary backlight).
        {"no screensaver, no coupling", 0, 600, 1200, 60, 0, 600, 60},
        {"raising dim takes sleep with it", 1, 60, 120, 0, 300, 300, 300},
        {"an inconsistent stored pair is corrected at init", 1, 600, 60, 0, 0, 600, 600},
    };
    helix::Config* config = helix::Config::get_instance();
    auto& settings = DisplaySettingsManager::instance();
    const auto reinit = [&settings] {
        settings.deinit_subjects();
        settings.init_subjects();
    };
    for (const Row& row : rows) {
        INFO(row.name);
        config->set<int>("/display/screensaver_type", row.saver);
        config->set<int>("/display/dim_sec", row.dim);
        config->set<int>("/display/sleep_sec", row.sleep);
        reinit();
        REQUIRE_FALSE(settings.has_dimming_control()); // no DisplayManager
        CHECK(settings.should_couple_sleep_to_dim() == (row.saver != 0));
        if (row.set_sleep) {
            settings.set_display_sleep_sec(row.set_sleep);
        }
        if (row.set_dim) {
            settings.set_display_dim_sec(row.set_dim);
        }
        CHECK(settings.get_display_dim_sec() == row.want_dim);
        CHECK(settings.get_display_sleep_sec() == row.want_sleep);
        CHECK(config->get<int>("/display/sleep_sec", -1) == row.want_sleep);
    }
    // Left initialized: a torn down manager withdraws settings_animations_enabled,
    // and later modal tests would then run with animations on.
    reinit();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "awake path starts the screensaver at the Dim timeout on a no-backlight device",
                 "[application][display][sleep][screensaver][1049]") {
    helix::Config* config = helix::Config::get_instance();
    config->set<int>("/display/screensaver_type", 1); // enabled
    config->set<int>("/display/dim_sec", 600);
    config->set<int>("/display/sleep_sec", 1200);
    DisplaySettingsManager::instance().deinit_subjects();
    DisplaySettingsManager::instance().init_subjects();

    DisplayManager mgr; // no init() → m_backlight is null (no-backlight device)
    // Drive the dim stage deterministically with a 1s dim timeout; the sleep
    // timeout stays at 1200s so the sleep branch does not fire. With no backlight,
    // can_dim is false — the dim/screensaver branch is reached only because a
    // screensaver is enabled.
    mgr.set_dim_timeout(1);

    // Advance LVGL's tick past the 1s dim timeout. In headless tests the tick is
    // manual (process_lvgl drives lv_tick_inc) — a wall-clock sleep would NOT
    // move lv_display_get_inactive_time(), so use process_lvgl, not delay().
    lv_display_trigger_activity(nullptr);
    process_lvgl(1300);

    REQUIRE_FALSE(mgr.is_display_sleeping());
    mgr.check_display_sleep();

    // The dim/screensaver branch must have been reached and the screensaver
    // started (display marked dimmed, not slept).
    REQUIRE(mgr.is_display_dimmed());
    REQUIRE_FALSE(mgr.is_display_sleeping());
    // The tick that dimmed the display published it for the memory snapshot.
    CHECK(helix::telemetry_context::display_sleep.code.load() == 1);

    mgr.wake_display();
    DisplaySettingsManager::instance().deinit_subjects();
    DisplaySettingsManager::instance().init_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "power-off is used only with no hardware blank and no usable backlight",
                 "[application][display][sleep][poweroff][1049][1594][1708]") {
    struct Row {
        const char* name;
        bool hardware_blank, backlight, supports_power_off;
        bool powers_off;
    };
    const Row rows[] = {
        {"HDMI / CB1", false, false, true, true},
        // DPMS-off would wedge the U1's VOP2 CRTC; its backlight goes to zero instead.
        {"usable backlight", false, true, true, false},
        {"hardware blank", true, false, true, false},
        {"backend cannot", false, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DisplayManager mgr;
        auto backend =
            std::make_unique<FakePowerOffBackend>(row.supports_power_off, DisplayBackendType::DRM);
        FakePowerOffBackend* raw = backend.get();
        DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
        DisplayManagerTestAccess::set_backlight(mgr,
                                                std::make_unique<FakeBacklight>(row.backlight));
        DisplayManagerTestAccess::set_use_hardware_blank(mgr, row.hardware_blank);

        // The gate init() runs, against the injected state.
        CHECK(DisplayManagerTestAccess::compute_use_power_off(mgr) == row.powers_off);
        DisplayManagerTestAccess::enter_sleep(mgr, 60);
        CHECK(raw->power_off_calls == (row.powers_off ? 1 : 0));
        DisplayManagerTestAccess::restore_display_output(mgr);
    }
}

// DRM DPMS-off is undone by the next LVGL commit, and any invalidation resumes a
// paused refresh timer, so a powered-off panel needs the flush callback swapped out.
TEST_CASE_METHOD(LVGLTestFixture,
                 "power-off sleep swaps the flush out, and every wake puts it back",
                 "[application][display][sleep][poweroff][drm][1049][egl_upload]") {
    DisplayManager mgr;
    auto backend =
        std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/true, DisplayBackendType::DRM);
    FakePowerOffBackend* raw = backend.get();
    DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
    DisplayManagerTestAccess::set_use_hardware_blank(mgr, false);
    DisplayManagerTestAccess::set_use_power_off(mgr, true);
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    DisplayManagerTestAccess::set_display(mgr, disp);
    lv_display_set_flush_cb(disp, test_sentinel_flush_cb);

    DisplayManagerTestAccess::enter_sleep(mgr, 60);
    REQUIRE(DisplayManagerTestAccess::is_flush_suppressed(mgr));

    DisplayManagerTestAccess::restore_display_output(mgr);
    REQUIRE(disp->flush_cb == test_sentinel_flush_cb);
    CHECK(raw->full_upload_requests == 1);
    // Nothing is swapped out on a second wake, so nothing asks again.
    DisplayManagerTestAccess::restore_display_output(mgr);
    CHECK(raw->full_upload_requests == 1);

    // The backend goes away before the wake (a swap, or teardown racing a wake):
    // a no-op flush left installed would freeze the panel.
    DisplayManagerTestAccess::enter_sleep(mgr, 60);
    REQUIRE(DisplayManagerTestAccess::is_flush_suppressed(mgr));
    DisplayManagerTestAccess::set_backend(mgr, nullptr);
    DisplayManagerTestAccess::restore_display_output(mgr);
    CHECK_FALSE(DisplayManagerTestAccess::is_flush_suppressed(mgr));
    CHECK(disp->flush_cb == test_sentinel_flush_cb);

    DisplayManagerTestAccess::set_display(mgr, nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a repeated sleep overlay create or destroy keeps the hold "
                 "balanced",
                 "[application][display][sleep][screen_hide]") {
    REQUIRE_FALSE(helix::active_screen_hide_hold().is_held());
    DisplayManager mgr;
    use_overlay_sleep(mgr);
    lv_obj_t* screen = lv_screen_active();

    DisplayManagerTestAccess::enter_sleep(mgr, 60);
    CHECK(lv_obj_is_hidden(screen));
    DisplayManagerTestAccess::create_sleep_overlay(mgr);
    DisplayManagerTestAccess::destroy_sleep_overlay(mgr);
    CHECK(DisplayManagerTestAccess::sleep_overlay(mgr) == nullptr);
    CHECK_FALSE(lv_obj_is_hidden(screen));
    DisplayManagerTestAccess::destroy_sleep_overlay(mgr);
    CHECK_FALSE(lv_obj_is_hidden(screen));
    CHECK_FALSE(helix::active_screen_hide_hold().is_held());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "an overlay sleep handed to Android and back keeps the panel dark until a wake",
                 "[application][display][sleep][android][kiosk]") {
    DisplayManager mgr;
    use_overlay_sleep(mgr);
    DisplayManagerTestAccess::enter_sleep(mgr, 60);
    REQUIRE(DisplayManagerTestAccess::last_sleep_mechanism(mgr) ==
            helix::SleepMechanism::SoftwareOverlay);

    // Unplugged: Android's timeout takes over, and the panel stays dark until it runs.
    DisplayManagerTestAccess::follow_host_never_sleeps(mgr, false);
    REQUIRE(DisplayManagerTestAccess::last_sleep_mechanism(mgr) ==
            helix::SleepMechanism::HostSleep);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(mgr) != nullptr);
    REQUIRE(mgr.is_display_sleeping());

    // Plugged back in before the timeout ran: the overlay sleep resumes.
    DisplayManagerTestAccess::follow_host_never_sleeps(mgr, true);
    REQUIRE(DisplayManagerTestAccess::last_sleep_mechanism(mgr) ==
            helix::SleepMechanism::SoftwareOverlay);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(mgr) != nullptr);

    DisplayManagerTestAccess::restore_display_output(mgr);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(mgr) == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "a failed power_off() still falls back to the overlay",
                 "[application][display][sleep][1245]") {
    DisplayManager mgr;
    auto backend = std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/false);
    FakePowerOffBackend* raw = backend.get();
    DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
    DisplayManagerTestAccess::set_use_hardware_blank(mgr, false);
    // The capability probe can disagree with what the backend then does.
    DisplayManagerTestAccess::set_use_power_off(mgr, true);

    DisplayManagerTestAccess::enter_sleep(mgr, 60);

    REQUIRE(raw->power_off_calls == 1);
    REQUIRE(DisplayManagerTestAccess::last_sleep_mechanism(mgr) ==
            helix::SleepMechanism::SoftwareOverlay);
    REQUIRE(DisplayManagerTestAccess::sleep_overlay(mgr) != nullptr);
    REQUIRE_FALSE(DisplayManagerTestAccess::is_flush_suppressed(mgr));

    DisplayManagerTestAccess::restore_display_output(mgr);
}

namespace {
/// Records whether the active screen was hidden when a refresh pass started.
struct RefreshProbe {
    int refreshes = 0;
    bool screen_hidden_at_first = false;

    static void on_refr_start(lv_event_t* e) {
        auto* probe = static_cast<RefreshProbe*>(lv_event_get_user_data(e));
        if (probe->refreshes++ == 0) {
            probe->screen_hidden_at_first = lv_obj_is_hidden(lv_screen_active());
        }
    }
};
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "every sleep mechanism hides the screen and shows it before the wake frame",
                 "[application][display][sleep][poweroff][screen_hide][2037]") {
    struct Case {
        const char* name;
        bool hardware_blank; // outranks power-off
        bool power_off;
        helix::SleepMechanism expected;
        int blank_calls, power_off_calls; // the wake undoes each with its own call
        bool flush_swapped;               // the overlay has to render, so keeps the flush
    };
    const Case cases[] = {
        {"hardware blank", true, true, helix::SleepMechanism::HardwareBlank, 1, 0, false},
        {"panel power-off", false, true, helix::SleepMechanism::PanelPowerOff, 0, 1, true},
        {"software overlay", false, false, helix::SleepMechanism::SoftwareOverlay, 0, 0, false},
    };
    for (const Case& c : cases) {
        INFO(c.name);
        DisplayManager mgr;
        auto backend = std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/c.power_off);
        FakePowerOffBackend* raw = backend.get();
        DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
        DisplayManagerTestAccess::set_use_hardware_blank(mgr, c.hardware_blank);
        DisplayManagerTestAccess::set_use_power_off(mgr, c.power_off);
        lv_display_t* disp = lv_display_get_default();
        DisplayManagerTestAccess::set_display(mgr, disp);
        lv_display_set_flush_cb(disp, test_sentinel_flush_cb);
        lv_obj_t* screen = lv_screen_active();

        DisplayManagerTestAccess::enter_sleep(mgr, 60);
        REQUIRE(mgr.is_display_sleeping());
        REQUIRE(DisplayManagerTestAccess::last_sleep_mechanism(mgr) == c.expected);
        CHECK(lv_obj_is_hidden(screen));
        CHECK(helix::active_screen_hide_hold().is_held());
        CHECK(raw->blank_calls == c.blank_calls);
        CHECK(raw->power_off_calls == c.power_off_calls);
        CHECK(DisplayManagerTestAccess::is_flush_suppressed(mgr) == c.flush_swapped);
        CHECK((disp->flush_cb != test_sentinel_flush_cb) == c.flush_swapped);

        RefreshProbe probe;
        lv_display_add_event_cb(disp, RefreshProbe::on_refr_start, LV_EVENT_REFR_START, &probe);
        mgr.wake_display();
        lv_display_remove_event_cb_with_user_data(disp, RefreshProbe::on_refr_start, &probe);

        CHECK(probe.refreshes >= 1);
        CHECK_FALSE(probe.screen_hidden_at_first);
        CHECK_FALSE(helix::active_screen_hide_hold().is_held());
        CHECK(raw->unblank_calls == c.blank_calls);
        CHECK(raw->power_on_calls == c.power_off_calls);
        CHECK(disp->flush_cb == test_sentinel_flush_cb);
        DisplayManagerTestAccess::set_display(mgr, nullptr);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a display manager destroyed asleep takes its overlay and hold with it",
                 "[application][display][sleep][screen_hide]") {
    lv_obj_t* screen = lv_screen_active();
    const uint32_t top_children = lv_obj_get_child_count(lv_layer_top());
    {
        DisplayManager mgr;
        use_overlay_sleep(mgr);
        DisplayManagerTestAccess::enter_sleep(mgr, 60);
        REQUIRE(DisplayManagerTestAccess::sleep_overlay(mgr) != nullptr);
        REQUIRE(lv_obj_get_child_count(lv_layer_top()) == top_children + 1);
    }
    CHECK(lv_obj_get_child_count(lv_layer_top()) == top_children);
    CHECK_FALSE(helix::active_screen_hide_hold().is_held());
    CHECK_FALSE(lv_obj_is_hidden(screen));
}

// Refresh period across sleep and input rebuilds

namespace {

void noop_pointer_read(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    data->state = LV_INDEV_STATE_RELEASED;
}

lv_indev_t* create_noop_pointer() {
    lv_indev_t* indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, noop_pointer_read);
    return indev;
}

/// A backend whose pointer is a real LVGL input device, so an input rebuild creates one.
class IndevBackend : public FakePowerOffBackend {
  public:
    IndevBackend() : FakePowerOffBackend(/*supports_power_off=*/false) {}

    lv_indev_t* create_input_pointer() override {
        return create_noop_pointer();
    }
};

/// A manager with a real pointer from its backend, paced by @p timing.
struct PacedManager {
    DisplayManager mgr;
    explicit PacedManager(const helix::RefreshTiming& timing) {
        DisplayManagerTestAccess::set_backend(mgr, std::make_unique<IndevBackend>());
        DisplayManagerTestAccess::set_refresh_timing(mgr, timing);
    }
    ~PacedManager() {
        DisplayManagerTestAccess::delete_pointer_input(mgr);
    }
};

} // namespace

#if HELIX_ENABLE_SCREENSAVER
TEST_CASE_METHOD(LVGLTestFixture,
                 "entering sleep gives back a running screensaver's refresh period",
                 "[application][display][sleep][refresh_period]") {
    helix::ScopedTimerPeriods timers;
    helix::ScopedEnv global("HELIX_REFR_PERIOD_MS");
    helix::ScopedEnv scope("HELIX_REFR_PERIOD_SCOPE");
    helix::ScopedEnv saver("HELIX_SCREENSAVER_REFR_PERIOD_MS");
    unsetenv("HELIX_REFR_PERIOD_MS");
    unsetenv("HELIX_REFR_PERIOD_SCOPE");
    setenv("HELIX_SCREENSAVER_REFR_PERIOD_MS", "16", 1);
    helix::apply_refresh_timing(helix::refresh_timing_from_env());
    const uint32_t baseline = helix::default_refr_timer_period();
    REQUIRE(baseline != 16);

    DisplayManager mgr;
    use_overlay_sleep(mgr);
    struct StopSavers {
        ~StopSavers() {
            ScreensaverManager::instance().stop();
        }
    } stop_savers;

    auto& savers = ScreensaverManager::instance();
    savers.start(ScreensaverType::FLYING_TOASTERS);
    REQUIRE(savers.is_active());
    DisplayManagerTestAccess::set_screensaver_active(mgr, true);
    CHECK(helix::default_refr_timer_period() == 16);

    DisplayManagerTestAccess::enter_sleep(mgr, 60);

    CHECK_FALSE(savers.is_active());
    CHECK_FALSE(helix::active_refresh_period_hold().is_held());
    CHECK(helix::default_refr_timer_period() == baseline);
    CHECK(helix::anim_timer_period() == baseline);

    DisplayManagerTestAccess::restore_display_output(mgr);
}
#endif

TEST_CASE_METHOD(LVGLTestFixture, "input setup paces its new devices by the refresh timing",
                 "[application][display][refresh_period]") {
    helix::ScopedTimerPeriods timers;
    helix::RefreshTiming timing;
    timing.refr_period_ms = 20;
    timing.scope_all = GENERATE(true, false);
    CAPTURE(timing.scope_all);

    lv_indev_t* probe = create_noop_pointer();
    const uint32_t default_read_period = lv_indev_get_read_timer(probe)->period;
    lv_indev_delete(probe);
    REQUIRE(default_read_period != 20);

    PacedManager paced(timing);
    DisplayManager& mgr = paced.mgr;

    DisplayManagerTestAccess::create_input_devices(mgr);

    lv_indev_t* pointer = mgr.pointer_input();
    REQUIRE(pointer != nullptr);
    const lv_timer_t* read = lv_indev_get_read_timer(pointer);
    REQUIRE(read != nullptr);
    CHECK(read->period == (timing.scope_all ? 20u : default_read_period));
    CHECK(helix::default_refr_timer_period() == 20);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "input setup keeps a held screensaver refresh period until release",
                 "[application][display][refresh_period]") {
    helix::ScopedTimerPeriods timers;
    helix::RefreshTiming timing;
    timing.refr_period_ms = 20;
    timing.screensaver_refr_period_ms = 16;
    helix::apply_refresh_timing(timing);
    REQUIRE(helix::default_refr_timer_period() == 20);

    PacedManager paced(timing);
    DisplayManager& mgr = paced.mgr;
    struct ReleaseHold {
        ~ReleaseHold() {
            helix::active_refresh_period_hold().release();
        }
    } release_hold;

    auto& hold = helix::active_refresh_period_hold();
    hold.acquire();
    REQUIRE(helix::default_refr_timer_period() == 16);

    DisplayManagerTestAccess::create_input_devices(mgr);

    CHECK(hold.is_held());
    CHECK(helix::default_refr_timer_period() == 16);
    CHECK(helix::anim_timer_period() == 16);

    hold.release();
    CHECK(helix::default_refr_timer_period() == 20);
    CHECK(helix::anim_timer_period() == 20);
}

// A backend that presents only the areas LVGL flushes keeps stale pixels wherever
// the image changed without a flush reaching it, so those paths ask for a full upload.

TEST_CASE_METHOD(LVGLTestFixture,
                 "a change that bypasses the flush asks the backend for a full upload",
                 "[application][display][egl_upload]") {
    struct Row {
        const char* name;
        void (*act)(DisplayManager&);
    };
    const Row rows[] = {
        {"a color transform change",
         [](DisplayManager& mgr) { mgr.set_color_transform(0.8f, 20, 0); }},
        {"putting back a swapped-out flush callback",
         [](DisplayManager& mgr) { mgr.restore_flush_cb(test_sentinel_flush_cb); }},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DisplayManager mgr;
        auto backend = std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/false,
                                                             DisplayBackendType::DRM);
        FakePowerOffBackend* raw = backend.get();
        DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
        lv_display_t* disp = lv_display_get_default();
        REQUIRE(disp != nullptr);
        DisplayManagerTestAccess::set_display(mgr, disp);
        lv_display_set_flush_cb(
            disp, [](lv_display_t* d, const lv_area_t*, uint8_t*) { lv_display_flush_ready(d); });
        REQUIRE(raw->full_upload_requests == 0);

        row.act(mgr);
        CHECK(raw->full_upload_requests == 1);

        DisplayManagerTestAccess::set_display(mgr, nullptr);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the splash handoff's flush restore asks the backend for a full upload",
                 "[application][display][egl_upload]") {
    DisplayManager mgr;
    auto backend = std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/false,
                                                         DisplayBackendType::DRM);
    FakePowerOffBackend* raw = backend.get();
    DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    DisplayManagerTestAccess::set_display(mgr, disp);
    lv_display_set_flush_cb(disp, test_sentinel_flush_cb);

    const pid_t splash_pid = fork();
    if (splash_pid == 0) {
        pause();
        _exit(0);
    }
    REQUIRE(splash_pid > 0);

    helix::application::SplashScreenManager splash;
    splash.start(splash_pid);
    splash.begin_render_suppression(splash_pid);
    CHECK(disp->flush_cb != test_sentinel_flush_cb);

    splash.restore_flush_callback(&mgr);
    CHECK(disp->flush_cb == test_sentinel_flush_cb);
    CHECK(raw->full_upload_requests == 1);

    // Only a saved callback is restored, so the failsafe's restore adds no upload.
    splash.arm_invalidation_failsafe(0);
    splash.run_handoff_frame(&mgr,
                             helix::application::SplashScreenManager::kInvalidationFailsafeMs);
    CHECK(raw->full_upload_requests == 1);

    kill(splash_pid, SIGKILL);
    waitpid(splash_pid, nullptr, 0);
    DisplayManagerTestAccess::set_display(mgr, nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "panel power-off hides the screen until the flush is restored",
                 "[application][display][sleep][poweroff][screen_hide][wake_frame][2037]") {
    // Nothing is drawn while the panel is off, so a widget waiting on its own
    // draw must see the screen as hidden rather than stalled.
    REQUIRE_FALSE(helix::active_screen_hide_hold().is_held());
    DisplayManager mgr;
    DisplayManagerTestAccess::set_backend(
        mgr, std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/true));
    DisplayManagerTestAccess::set_use_hardware_blank(mgr, false);
    DisplayManagerTestAccess::set_use_power_off(mgr, true);
    lv_display_t* disp = lv_display_get_default();
    DisplayManagerTestAccess::set_display(mgr, disp);
    lv_display_set_flush_cb(disp, test_sentinel_flush_cb);
    lv_obj_t* screen = lv_screen_active();
    REQUIRE_FALSE(lv_obj_is_hidden(screen));

    DisplayManagerTestAccess::enter_sleep(mgr, 60);
    REQUIRE(DisplayManagerTestAccess::last_sleep_mechanism(mgr) ==
            helix::SleepMechanism::PanelPowerOff);
    REQUIRE(DisplayManagerTestAccess::is_flush_suppressed(mgr));
    CHECK(lv_obj_is_hidden(screen));

    // Two wakes in one batch (a fault dialog and a print ending) owe the first frame to
    // the loop. The second must not restore the flush while the panel is still off, or
    // the next refresh page-flips a stale frame onto it.
    if (GENERATE(false, true)) {
        helix::ui::queue_update("test::double_wake", [&mgr] {
            mgr.wake_display();
            mgr.wake_display();
        });
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE_FALSE(mgr.is_display_sleeping());
        CHECK(disp->flush_cb != test_sentinel_flush_cb);
        CHECK(lv_obj_is_hidden(screen));

        mgr.check_display_sleep();
        CHECK(disp->flush_cb == test_sentinel_flush_cb);
        CHECK_FALSE(lv_obj_is_hidden(screen));
    }

    DisplayManagerTestAccess::restore_display_output(mgr);
    CHECK_FALSE(DisplayManagerTestAccess::is_flush_suppressed(mgr));
    CHECK_FALSE(lv_obj_is_hidden(screen));
    CHECK_FALSE(helix::active_screen_hide_hold().is_held());

    DisplayManagerTestAccess::set_display(mgr, nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a touch device lost at panel power-off wakes the panel to let it return",
                 "[application][display][sleep][poweroff][2069]") {
    const auto [panel_off, power_off_explicit] =
        GENERATE(table<bool, bool>({{true, false}, {true, true}, {false, false}}));
    CAPTURE(panel_off, power_off_explicit);
    const auto mechanism =
        panel_off ? helix::SleepMechanism::PanelPowerOff : helix::SleepMechanism::SoftwareOverlay;

    DisplayManager mgr;
    auto backend = std::make_unique<FakePowerOffBackend>(/*supports_power_off=*/panel_off);
    FakePowerOffBackend* raw = backend.get();
    DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
    DisplayManagerTestAccess::set_use_hardware_blank(mgr, false);
    DisplayManagerTestAccess::set_use_power_off(mgr, panel_off);
    DisplayManagerTestAccess::set_power_off_explicit(mgr, power_off_explicit);
    DisplayManagerTestAccess::set_pointer(mgr, create_noop_pointer());
    DisplayManagerTestAccess::watch_pointer(mgr);

    DisplayManagerTestAccess::enter_sleep(mgr, 60);
    REQUIRE(DisplayManagerTestAccess::last_sleep_mechanism(mgr) == mechanism);
    REQUIRE_FALSE(DisplayManagerTestAccess::wake_requested(mgr));

    // lv_evdev deletes its device when the controller drops off the bus.
    lv_indev_delete(mgr.pointer_input());
    REQUIRE(mgr.pointer_input() == nullptr);

    CHECK(DisplayManagerTestAccess::wake_requested(mgr) == panel_off);
    DisplayManagerTestAccess::restore_display_output(mgr);
    if (panel_off) {
        CHECK(raw->power_on_calls == 1);
        // The next sleep keeps the panel powered, even when the user chose power-off:
        // on this panel every power-off would drop touch again.
        DisplayManagerTestAccess::enter_sleep(mgr, 60);
        CHECK(raw->power_off_calls == 1);
        CHECK(DisplayManagerTestAccess::last_sleep_mechanism(mgr) ==
              helix::SleepMechanism::SoftwareOverlay);
        DisplayManagerTestAccess::restore_display_output(mgr);
    }
}
