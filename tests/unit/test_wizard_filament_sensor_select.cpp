// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard_filament_sensor_select.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "lvgl/lvgl.h"
#include "misc/lv_timer_private.h" // timer_cb — assert the cancel neutered it
#include "printer_discovery.h"
#include "printer_hardware.h"
#include "printer_state.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

class WizardFilamentSensorSelectTestFixture : public LVGLTestFixture {
  public:
    WizardFilamentSensorSelectTestFixture() {
        // Initialize FilamentSensorManager subjects (idempotent)
        sensor_mgr().init_subjects();

        // Reset state for test isolation
        FilamentSensorManagerTestAccess::reset(sensor_mgr());

        // Anchor the wizard's AMS filter to a no-MMU baseline. The wizard
        // consults get_printer_state().get_discovery() through
        // is_standalone_filament_sensor(); PrinterState is a
        // singleton, so a prior test that installed an MMU discovery
        // could otherwise flip the filter and make our "standalone"
        // expectations (e.g. "toolhead") fail. Capture the prior state
        // in saved_discovery_ so we can restore it in the dtor — leaving
        // a permanently-empty discovery behind would leak into any later
        // test that exercises PrinterState directly.
        saved_discovery_ = get_printer_state().get_discovery();
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
        // set_hardware fans out through capabilities_state_.set_hardware,
        // which sets lv_subjects; per L048, drain before assertions so
        // queued observer notifications can't race the test body.
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    ~WizardFilamentSensorSelectTestFixture() {
        // Reset after each test, then restore the prior PrinterState
        // discovery so subsequent fixtures in this shard see whatever
        // they expected (not a forcibly-empty discovery).
        FilamentSensorManagerTestAccess::reset(sensor_mgr());
        get_printer_state().set_hardware(std::move(saved_discovery_));
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

  protected:
    FilamentSensorManager& sensor_mgr() {
        return FilamentSensorManager::instance();
    }

    void discover_standalone_sensors(const std::vector<std::string>& sensors) {
        discover_filament_sensors(sensor_mgr(), sensors);
    }

    std::vector<std::string> runout_sensors() {
        std::vector<std::string> names;
        for (const auto& s : sensor_mgr().get_sensors()) {
            if (s.role == FilamentSensorRole::RUNOUT) {
                names.push_back(s.sensor_name);
            }
        }
        return names;
    }

  private:
    helix::PrinterDiscovery saved_discovery_;
};

TEST_CASE_METHOD(WizardFilamentSensorSelectTestFixture,
                 "WizardFilamentSensorSelectStep - skip, count and auto-configured runout",
                 "[wizard][filament][count][skip][autoconfig]") {
    struct Row {
        const char* name;
        std::vector<std::string> sensors;
        size_t standalone;
        bool skip; // nothing to choose with fewer than two
        std::vector<std::string> runout_at_discovery;
        std::vector<std::string> runout_configured;
    };
    const std::string sw = "filament_switch_sensor ";
    const std::string motion = "filament_motion_sensor ";
    const std::vector<std::string> ams = {sw + "lane_1", sw + "slot_2", sw + "turtle_1",
                                          sw + "afc_hub"};
    const Row rows[] = {
        {"none", {}, 0, true, {}, {}},
        {"one unnamed", {sw + "fsensor"}, 1, true, {}, {"fsensor"}},
        {"one named runout", {sw + "runout"}, 1, true, {"runout"}, {"runout"}},
        {"name with spaces",
         {sw + "my runout sensor"},
         1,
         true,
         {"my runout sensor"},
         {"my runout sensor"}},
        {"motion sensor", {motion + "encoder"}, 1, true, {}, {"encoder"}},
        {"two, first taken", {sw + "sensor_a", sw + "sensor_b"}, 2, false, {}, {"sensor_a"}},
        {"three",
         {sw + "runout", sw + "toolhead", motion + "encoder"},
         3,
         false,
         {"runout"},
         {"runout"}},
        {"AMS only", ams, 0, true, {}, {}},
        {"AMS ignored", {sw + "lane_1", sw + "fsensor"}, 1, true, {}, {"fsensor"}},
        {"mixed",
         {sw + "runout", sw + "lane_1", sw + "toolhead", sw + "slot_2"},
         2,
         false,
         {"runout"},
         {"runout"}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FilamentSensorManagerTestAccess::reset(sensor_mgr());
        WizardFilamentSensorSelectStep step;
        step.init_subjects();
        discover_standalone_sensors(row.sensors);

        // The step asks the manager directly, so no create() is needed.
        CHECK(step.get_standalone_sensor_count() == row.standalone);
        CHECK(step.should_skip() == row.skip);
        CHECK(runout_sensors() == row.runout_at_discovery);
        step.auto_configure_single_sensor();
        CHECK(runout_sensors() == row.runout_configured);
    }

    // A rediscovery replaces what the step sees.
    WizardFilamentSensorSelectStep step;
    step.init_subjects();
    discover_standalone_sensors({sw + "sensor_a", sw + "sensor_b", sw + "sensor_c"});
    CHECK(step.get_standalone_sensor_count() == 3);
    discover_standalone_sensors({});
    CHECK(step.get_standalone_sensor_count() == 0);
}

// Deferred refresh one-shot must not outlive the step (prestonbrown/helixscreen#1577)
// cleanup() cancels the one-shot, so the navigation path is covered. A teardown
// that destroys the step WITHOUT calling cleanup() first must not leave it
// armed on a freed `this`: StaticPanelRegistry::destroy_all() runs BEFORE
// lv_deinit() (application.cpp), so at destructor time the timer really is
// still in LVGL's list. Same shape as the connection step's auto-probe timer.

TEST_CASE_METHOD(LVGLTestFixture,
                 "Filament sensor step: destructor cancels the deferred refresh timer",
                 "[wizard][filament][timer][regression][1577]") {
    auto step = std::make_unique<WizardFilamentSensorSelectStep>();
    step->schedule_deferred_refresh();

    lv_timer_t* timer = step->refresh_timer_for_test();
    REQUIRE(timer != nullptr);
    REQUIRE(timer->timer_cb != nullptr);

    // Destroy without cleanup() — the teardown path that must cancel too.
    step.reset();

    // Neutered, not deleted: lv_timer_cancel_safe() nulls the callback and lets
    // lv_timer_handler reap the timer on its next pass. Reading it here is safe
    // because the timer is LVGL-owned memory, not the step's.
    REQUIRE(timer->timer_cb == nullptr);

    // A still-armed one-shot would dispatch into the freed step here.
    process_lvgl(2000);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Filament sensor step: cleanup cancels the deferred refresh timer",
                 "[wizard][filament][timer][1577]") {
    auto step = std::make_unique<WizardFilamentSensorSelectStep>();
    step->schedule_deferred_refresh();

    lv_timer_t* timer = step->refresh_timer_for_test();
    REQUIRE(timer != nullptr);
    REQUIRE(timer->timer_cb != nullptr);

    // Navigating away mid-window: the pending refresh must not fire into the
    // screen teardown that follows.
    step->cleanup();

    REQUIRE(timer->timer_cb == nullptr);
    REQUIRE(step->refresh_timer_for_test() == nullptr);

    process_lvgl(2000);
}
