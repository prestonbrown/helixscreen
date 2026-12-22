// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wizard_filament_sensor_select.cpp
 * @brief Unit tests for WizardFilamentSensorSelectStep skip logic and auto-configuration
 */

#include "ui_wizard_filament_sensor_select.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "printer_discovery.h"
#include "printer_hardware.h"
#include "printer_state.h"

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

// One standalone filter for the wizard and Settings

TEST_CASE_METHOD(
    WizardFilamentSensorSelectTestFixture,
    "WizardFilamentSensorSelectStep - the wizard and overlay agree on standalone sensors",
    "[wizard][filament][sensors]") {
    discover_standalone_sensors({"filament_switch_sensor runout", "filament_switch_sensor lane_1",
                                 "filament_switch_sensor toolhead",
                                 "filament_switch_sensor slot_2"});
    WizardFilamentSensorSelectStep step;

    std::vector<std::string> listed;
    for (const auto& entry : sensor_mgr().entries()) {
        if (sensor_mgr().listed_in_settings(entry)) {
            listed.push_back(entry.display_name);
        }
        CHECK(sensor_mgr().listed_in_settings(entry) ==
              is_standalone_filament_sensor(get_printer_state().get_discovery(), entry.klipper_name,
                                            AmsState::instance().filament_hardware_absent()));
    }
    CHECK(listed == std::vector<std::string>{"runout", "toolhead"});
    CHECK(step.get_standalone_sensor_count() == listed.size());
}
