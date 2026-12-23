// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_accel_sensor_manager.cpp
 * @brief The discovery sequence records accelerometer configfile sections (#1262)
 */

#include "../lvgl_test_fixture.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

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
