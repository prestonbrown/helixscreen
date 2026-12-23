// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_mock_probe_discovery.cpp
 * @brief Sensor discovery from `configfile.config`, over the mock
 *
 * ProbeSensorManager::discover() seeds from the probe's config section, so a
 * probe whose runtime status reports a null z_offset (flashforge_loadcell)
 * still gets its persisted offset.
 */

#include "../lvgl_test_fixture.h"
#include "accel_sensor_manager.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "probe_sensor_manager.h"
#include "test_helpers/scoped_env.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::sensors;
using json = nlohmann::json;

namespace {

class MockProbeDiscoveryFixture : public LVGLTestFixture {
  public:
    MockProbeDiscoveryFixture() {
        ProbeSensorManager::instance().init_subjects();
    }

    ~MockProbeDiscoveryFixture() override {
        // Leave no discovered sensor behind for the next test in this process:
        // the app wiring below feeds every manager, not only the probe's.
        for (auto* manager : helix::sensors::sensor_managers()) {
            manager->discover(PrinterDiscovery{});
        }
        helix::ui::UpdateQueue::instance().drain();
    }

  protected:
    /// What PrinterSession::setup_discovery_callbacks() does for probes: on
    /// hardware discovery, queue ProbeSensorManager::discover() onto the main
    /// thread with the discovery data, config sections included.
    static void wire_app_probe_discovery(MoonrakerClientMock& client) {
        client.set_on_hardware_discovered([](const helix::PrinterDiscovery& hardware) {
            helix::ui::queue_update([hw = hardware]() {
                auto& psm = ProbeSensorManager::instance();
                psm.discover(hw);
                psm.load_settings();
            });
        });
    }
};

} // namespace

TEST_CASE_METHOD(MockProbeDiscoveryFixture,
                 "A null z_offset in the probe status keeps the configfile's value",
                 "[mock][probe][discovery]") {
    helix::ScopedEnv probe_type{"HELIX_MOCK_PROBE_TYPE", "loadcell"};
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    wire_app_probe_discovery(client);

    bool discovered = false;
    client.discover_printer([&discovered]() { discovered = true; }, nullptr);
    REQUIRE(discovered);
    helix::ui::UpdateQueue::instance().drain();

    auto& psm = ProbeSensorManager::instance();
    REQUIRE(psm.sensor_count() > 0);
    psm.set_role("probe", static_cast<uint8_t>(ProbeSensorRole::Z_PROBE));
    REQUIRE(psm.get_z_offset() == Catch::Approx(-0.185f));

    json status;
    status["probe"]["last_z_result"] = 0.0;
    status["probe"]["z_offset"] = nullptr;
    psm.update_from_status(status);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(psm.get_z_offset() == Catch::Approx(-0.185f));
}

namespace {

/// Accelerometers have no get_status(), so they exist only once configfile.config
/// has been parsed, after the hardware-discovered pass. This wires what
/// init_subsystems_from_hardware() does for sensors; the sequence itself queues
/// rediscover_from_config() when the configfile arrives.
void wire_app_sensor_discovery(MoonrakerClientMock& client) {
    client.set_on_hardware_discovered([](const helix::PrinterDiscovery& hardware) {
        helix::ui::queue_update([hw = hardware]() {
            for (auto* manager : helix::sensors::sensor_managers()) {
                manager->discover(hw);
                manager->load_settings();
            }
        });
    });
}

std::set<std::string> accel_names() {
    std::set<std::string> names;
    for (const auto& entry : AccelSensorManager::instance().entries()) {
        names.insert(entry.klipper_name);
    }
    return names;
}

} // namespace

TEST_CASE_METHOD(MockProbeDiscoveryFixture,
                 "Discovery sequence lists configfile-only and Beacon accelerometers",
                 "[mock][accel][probe][discovery]") {
    helix::ScopedEnv probe_type{"HELIX_MOCK_PROBE_TYPE", "beacon"};
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    wire_app_sensor_discovery(client);

    bool discovered = false;
    client.discover_printer([&discovered]() { discovered = true; }, nullptr);
    REQUIRE(discovered);
    helix::ui::UpdateQueue::instance().drain();

    const auto names = accel_names();
    CHECK(names.count("adxl345") == 1);
    CHECK(names.count("beacon") == 1);
}
