// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_accel_sensor_manager.cpp
 * @brief Unit tests for AccelSensorManager
 *
 * Tests cover:
 * - Sensor discovery from classified configfile sections, beacon rules included
 * - The real discovery sequence records accelerometer configfile sections
 * - Status frames leave discovered state alone (accelerometers publish none)
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "accel_sensor_manager.h"
#include "accel_sensor_types.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::sensors;
using json = nlohmann::json;

// Test Fixture

namespace {

PrinterDiscovery discovery_of_config(const json& config) {
    PrinterDiscovery hw;
    hw.parse_config_keys(config);
    return hw;
}

class AccelSensorTestFixture : public LVGLTestFixture {
  public:
    AccelSensorTestFixture() {
        mgr().init_subjects();
        mgr().set_sync_mode(true);
        SensorManagerTestAccess::reconcile(mgr(), {});
    }

    ~AccelSensorTestFixture() override {
        SensorManagerTestAccess::reconcile(mgr(), {});
    }

  protected:
    AccelSensorManager& mgr() {
        return AccelSensorManager::instance();
    }

    void discover_config(const json& config) {
        mgr().discover(discovery_of_config(config));
    }

    void discover_test_sensors() {
        discover_config({{"adxl345", json::object()},
                         {"adxl345 bed", json::object()},
                         {"lis2dw hotend", json::object()}});
    }
};

} // namespace

// Discovery from config sections

TEST_CASE_METHOD(AccelSensorTestFixture, "AccelSensorManager - config-based discovery",
                 "[accel][discovery][config]") {
    using T = AccelSensorType;
    struct Sensor {
        const char* klipper_name;
        const char* display_name;
        T type;
    };
    struct Row {
        const char* name;
        const char* config;
        std::vector<Sensor> sensors; ///< in klipper_name order; null name is not checked
    };
    const Row rows[] = {
        {"plain adxl345", R"({"adxl345":{}})", {{"adxl345", "adxl345", T::ADXL345}}},
        {"named adxl345", R"({"adxl345 bed":{}})", {{"adxl345 bed", "bed", T::ADXL345}}},
        {"among other sections",
         R"({"adxl345":{},"adxl345 bed":{},"lis2dw hotend":{},"resonance_tester":{},
             "stepper_x":{}})",
         {{"adxl345", "adxl345", T::ADXL345},
          {"adxl345 bed", "bed", T::ADXL345},
          {"lis2dw hotend", "hotend", T::LIS2DW}}},
        {"the other chips",
         R"({"icm20948":{},"lis3dh toolhead":{},"mpu9250":{}})",
         {{"icm20948", "icm20948", T::ICM20948},
          {"lis3dh toolhead", "toolhead", T::LIS3DH},
          {"mpu9250", "mpu9250", T::MPU9250}}},
        {"no config", "{}", {}},
        {"no accelerometer", R"({"stepper_x":{},"extruder":{},"resonance_tester":{}})", {}},
        {"beacon with accel_scale",
         R"({"beacon":{"accel_scale":"16g","serial":"/dev/ttyUSB0"}})",
         {{"beacon", "beacon", T::LIS2DW}}},
        {"beacon with accel_axes_map",
         R"({"beacon":{"accel_axes_map":"x,y,z"}})",
         {{"beacon", "beacon", T::LIS2DW}}},
        {"beacon without accel fields",
         R"({"beacon":{"serial":"/dev/serial/by-id/usb-beacon"}})",
         {}},
        {"accel_chip names beacon",
         R"({"resonance_tester":{"accel_chip":"beacon"}})",
         {{nullptr, "beacon", T::LIS2DW}}},
        {"accel_chip_x names beacon",
         R"({"resonance_tester":{"accel_chip_x":"beacon"}})",
         {{nullptr, "beacon", T::LIS2DW}}},
        {"accel_chip_y names beacon",
         R"({"resonance_tester":{"accel_chip_y":"beacon"}})",
         {{nullptr, "beacon", T::LIS2DW}}},
        {"both beacon rules",
         R"({"beacon":{"accel_scale":"16g"},"resonance_tester":{"accel_chip":"beacon"}})",
         {{"beacon", "beacon", T::LIS2DW}}},
    };
    // One manager throughout: each discovery replaces the list before it.
    for (const Row& row : rows) {
        INFO(row.name);
        discover_config(json::parse(row.config));
        const auto entries = mgr().entries();
        REQUIRE(entries.size() == row.sensors.size());
        CHECK(lv_subject_get_int(mgr().count_subject()) == static_cast<int>(row.sensors.size()));
        for (size_t i = 0; i < entries.size(); ++i) {
            if (row.sensors[i].klipper_name) {
                CHECK(entries[i].klipper_name == row.sensors[i].klipper_name);
            }
            CHECK(entries[i].display_name == row.sensors[i].display_name);
            CHECK(static_cast<T>(entries[i].type) == row.sensors[i].type);
            CHECK(entries[i].available);
        }
    }
}

// Status frames

TEST_CASE_METHOD(AccelSensorTestFixture, "AccelSensorManager - status frames change nothing",
                 "[accel][state]") {
    discover_test_sensors();
    const int revision = lv_subject_get_int(mgr().revision_subject());

    json status;
    status["adxl345"]["connected"] = false;
    status["unknown_sensor"]["connected"] = true;
    mgr().update_from_status(status);
    mgr().update_from_status(json::object());

    REQUIRE(mgr().sensor_count() == 3);
    REQUIRE(mgr().entries()[0].available);
    REQUIRE(lv_subject_get_int(mgr().count_subject()) == 3);
    REQUIRE(lv_subject_get_int(mgr().revision_subject()) == revision);
}

// Discovery wiring (#1262)
//
// Klipper accelerometers have no get_status(), so they exist only in
// configfile.config. The discovery sequence's configfile arm records those
// sections in PrinterDiscovery; discover(hw) turns them into manager entries.

namespace {

/// Runs the REAL discovery sequence: MoonrakerClientMock overrides
/// discover_printer() with a shortcut, so the base implementation is called
/// directly while send_jsonrpc() still dispatches through the mock.
class AccelDiscoveryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    void discover_printer_real() {
        MoonrakerClient::discover_printer([]() {}, [](const std::string&) {});
    }
};

} // namespace

TEST_CASE("Discovery sequence's configfile arm records accelerometer sections", "[sensors][1262]") {
    LVGLTestFixture fixture;
    helix::testing::ShutdownFirst<AccelDiscoveryClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    client.discover_printer_real();

    const auto sections = client.hardware().sections_of({helix::hw::ObjectKind::Accelerometer});
    CHECK(std::find(sections.begin(), sections.end(), "adxl345") != sections.end());
}
