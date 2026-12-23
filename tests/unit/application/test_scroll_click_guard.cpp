// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_scroll_click_guard.cpp
 * @brief The post-scroll click guard's decision, and its place on the live input chain
 *
 * The first half drives ScrollClickGuard directly. The second builds a pointer
 * through the same DisplayManager setup init() runs and reads it through the
 * callback LVGL would call, so the guard counts only if that chain runs it.
 */

#include "../input_settings_test_helpers.h"
#include "config.h"
#include "display_backend.h"
#include "display_manager.h"
#include "input_settings_manager.h"
#include "lvgl_test_fixture.h"
#include "test_helpers/config_test_access.h"
#include "test_helpers/display_manager_test_access.h"
#include "test_helpers/scoped_env.h"

#include "../../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

constexpr lv_point_t DOWN{100, 100};
constexpr lv_point_t kScrolled{100, 200};
} // namespace

// The live chain

namespace {

lv_indev_data_t g_driver_sample{};

void scripted_driver_read(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    data->point = g_driver_sample.point;
    data->state = g_driver_sample.state;
}

/// A framebuffer backend: the type that gets the embedded input chain.
class ScriptedFbdevBackend : public DisplayBackend {
  public:
    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        lv_indev_t* indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, scripted_driver_read);
        return indev;
    }
    DisplayBackendType type() const override {
        return DisplayBackendType::FBDEV;
    }
    const char* name() const override {
        return "ScriptedFbdev";
    }
    bool is_available() const override {
        return true;
    }
};

/// Puts the shared Config document back as it was.
struct ConfigSnapshot {
    helix::Config* config = helix::Config::get_instance();
    json saved = helix::ConfigTestAccess::data(*config);
    ~ConfigSnapshot() {
        helix::ConfigTestAccess::data(*config) = saved;
    }
};

/// A DisplayManager whose pointer went through the setup init() runs, on an
/// embedded backend, with the scroll guard saved on or off.
class LiveChain {
  public:
    explicit LiveChain(bool guard_on) {
        snapshot_.config->set<bool>("/input/scroll_guard", guard_on);
        snapshot_.config->set<int>("/input/scroll_guard_cooldown_ms", 150);
        DisplayManagerTestAccess::set_active_instance(&mgr);
        DisplayManagerTestAccess::set_backend(mgr, std::make_unique<ScriptedFbdevBackend>());
        DisplayManagerTestAccess::create_input_devices(mgr);
        pointer_ = mgr.pointer_input();
        REQUIRE(pointer_ != nullptr);
        // What LVGL's read timer would call for this device.
        read_ = lv_indev_get_read_cb(pointer_);
    }
    ~LiveChain() {
        DisplayManagerTestAccess::delete_pointer_input(mgr);
        DisplayManagerTestAccess::set_active_instance(previous_);
        g_driver_sample = lv_indev_data_t{};
    }
    LiveChain(const LiveChain&) = delete;
    LiveChain& operator=(const LiveChain&) = delete;

    /// Advances the clock, has the driver report @p state at @p point, and returns
    /// the state the chain hands LVGL.
    lv_indev_state_t sample(lv_indev_state_t state, lv_point_t point, uint32_t advance_ms) {
        lv_tick_inc(advance_ms);
        g_driver_sample.state = state;
        g_driver_sample.point = point;
        lv_indev_data_t data{};
        read_(pointer_, &data);
        return data.state;
    }

    void scroll_and_lift() {
        sample(LV_INDEV_STATE_PRESSED, DOWN, 10);
        sample(LV_INDEV_STATE_PRESSED, kScrolled, 20);
        sample(LV_INDEV_STATE_RELEASED, kScrolled, 20);
    }

    DisplayManager mgr;

  private:
    helix::ScopedEnv env_guard_{"HELIX_SCROLL_GUARD", nullptr};
    helix::ScopedEnv env_cooldown_{"HELIX_SCROLL_GUARD_COOLDOWN_MS", nullptr};
    ConfigSnapshot snapshot_;
    DisplayManager* previous_ = DisplayManager::instance();
    lv_indev_t* pointer_ = nullptr;
    lv_indev_read_cb_t read_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "the pointer DisplayManager sets up runs the scroll guard",
                 "[input][scroll_guard][application][display]") {
    const bool guard_on = GENERATE(true, false);
    CAPTURE(guard_on);
    LiveChain chain(guard_on);

    chain.scroll_and_lift();

    // 100 ms after the lift: past the 80 ms default, inside the configured 150.
    const lv_indev_state_t ghost = chain.sample(LV_INDEV_STATE_PRESSED, kScrolled, 100);
    CHECK(ghost == (guard_on ? LV_INDEV_STATE_RELEASED : LV_INDEV_STATE_PRESSED));

    chain.sample(LV_INDEV_STATE_RELEASED, kScrolled, 10);
    CHECK(chain.sample(LV_INDEV_STATE_PRESSED, kScrolled, 50) == LV_INDEV_STATE_PRESSED);
}

TEST_CASE_METHOD(LVGLTestFixture, "a live scroll_limit change reaches the scroll guard",
                 "[input][scroll_guard][application][display]") {
    LiveChain chain(/*guard_on=*/true);
    helix_test::reset_input_settings_to_defaults();
    REQUIRE(helix::InputSettingsManager::instance().get_scroll_limit() == 10);

    // 15 px of travel: a scroll at the default 10 px limit, a tap at 20 px.
    helix::InputSettingsManager::instance().set_scroll_limit(20);
    constexpr lv_point_t kShortMove{100, 115};
    chain.sample(LV_INDEV_STATE_PRESSED, DOWN, 10);
    chain.sample(LV_INDEV_STATE_PRESSED, kShortMove, 20);
    chain.sample(LV_INDEV_STATE_RELEASED, kShortMove, 20);

    CHECK(chain.sample(LV_INDEV_STATE_PRESSED, kShortMove, 30) == LV_INDEV_STATE_PRESSED);

    helix_test::reset_input_settings_to_defaults();
}
