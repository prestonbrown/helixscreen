// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// MoonrakerAdvancedAPI::detect_belt_hardware. Accelerometers have no get_status(), so
// discovery seeds AccelSensorManager from the configfile sections (#1262).

#include "../../include/accel_sensor_manager.h"
#include "../../include/belt_tension_types.h"
#include "../../include/moonraker_advanced_api.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_discovery.h"
#include "../../include/printer_state.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_kinematics_env.h"
#include "core/update_queue.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

// Seeds AccelSensorManager from a configfile.config payload, the way discovery
// does: the config keys are classified by PrinterDiscovery, then the manager
// discovers from it.
//
// Draining on both sides keeps a callback some earlier test queued from
// repopulating the singleton on OUR drain, after the seed.
void seed_accel_manager(const nlohmann::json& config) {
    helix::ui::UpdateQueue::instance().drain();
    helix::PrinterDiscovery hw;
    hw.parse_config_keys(config);
    helix::sensors::AccelSensorManager::instance().discover(hw);
    helix::ui::UpdateQueue::instance().drain();
}

/// Points HELIX_MOCK_KINEMATICS at `value` for the scope and restores whatever
/// was there before; see tests/test_helpers/mock_kinematics_env.h.
using MockKinematicsGuard = helix_test::MockKinematicsEnv;

/// Runs detect_belt_hardware against a mock whose configfile reports
/// HELIX_MOCK_KINEMATICS and returns the hardware it detected.
helix::calibration::BeltTensionHardware detect_with_kinematics(const char* kinematics) {
    MockKinematicsGuard env(kinematics);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::GENERIC_COREXY);
    MoonrakerAPI api(client, state);
    MoonrakerAdvancedAPI advanced(client, api);

    bool completed = false;
    helix::calibration::BeltTensionHardware detected;
    advanced.detect_belt_hardware(
        [&](const helix::calibration::BeltTensionHardware& hw) {
            completed = true;
            detected = hw;
        },
        [&](const MoonrakerError&) {});
    REQUIRE(completed);
    return detected;
}

} // namespace

TEST_CASE("detect_belt_hardware reads has_adxl from the accelerometer sections",
          "[belt_tension][detect]") {
    LVGLTestFixture fixture;
    PrinterState state;
    state.init_subjects(false);
    struct Row {
        const char* section;
        bool has_adxl;
    };
    const Row rows[] = {
        {"adxl345", true}, {"adxl345 hotend", true}, {"lis2dw", true}, {"printer", false}};
    for (const Row& row : rows) {
        INFO(row.section);
        nlohmann::json config;
        config[row.section] = nlohmann::json::object();
        seed_accel_manager(config);

        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::GENERIC_COREXY);
        MoonrakerAPI api(client, state);
        MoonrakerAdvancedAPI advanced(client, api);
        bool completed = false;
        helix::calibration::BeltTensionHardware detected;
        advanced.detect_belt_hardware(
            [&](const helix::calibration::BeltTensionHardware& hw) {
                completed = true;
                detected = hw;
            },
            [&](const MoonrakerError&) {});
        REQUIRE(completed);
        CHECK(detected.has_adxl == row.has_adxl);
    }
}

// COREXY only where the two diagonals are the two belt paths (#1721).
TEST_CASE("detect_belt_hardware classifies kinematics", "[belt][detect]") {
    using Type = helix::calibration::KinematicsType;
    struct Row {
        const char* kinematics;
        Type type;
    };
    const Row rows[] = {
        {"corexz", Type::UNKNOWN},        {"limited_corexy", Type::COREXY},
        {"hybrid_corexy", Type::UNKNOWN}, {"delta", Type::UNKNOWN},
        {"cartesian", Type::CARTESIAN},   {"limited_cartesian", Type::CARTESIAN},
    };
    for (const Row& row : rows) {
        INFO(row.kinematics);
        const auto detected = detect_with_kinematics(row.kinematics);
        CHECK(detected.kinematics == row.type);
        CHECK(detected.kinematics_name == row.kinematics);
    }
}
