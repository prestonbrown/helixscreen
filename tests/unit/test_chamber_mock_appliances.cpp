// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(HelixTestFixture, "mock chamber appliances are discovered and report status",
                 "[chamber][mock][1290]") {
    struct Row {
        const char* objects; // HELIX_MOCK_OBJECTS; empty: the persona's own
        MoonrakerClientMock::PrinterType type;
        const char* heater;
        const char* diagnostics;
        std::vector<std::string> frame_objects;
    };
    const auto voron = MoonrakerClientMock::PrinterType::VORON_24;
    const Row rows[] = {
        {"heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter",
         voron,
         "heater_generic dragonbreath",
         "dragonbreath",
         {"heater_generic dragonbreath", "dragonbreath", "output_pin dragonbreath_filter"}},
        {"heater_generic panda_breath panda_breath",
         voron,
         "heater_generic panda_breath",
         "panda_breath",
         {"heater_generic panda_breath", "panda_breath"}},
        {"",
         MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS,
         "heater_generic chamber_heater",
         "",
         {"heater_generic chamber_heater", "temperature_fan chamber_fan"}},
    };
    for (const auto& row : rows) {
        INFO(row.heater);
        ScopedEnv objects_env("HELIX_MOCK_OBJECTS", row.objects);
        MoonrakerClientMock client(row.type);

        const PrinterDiscovery hw = client.hardware();
        CHECK(hw.chamber_heater_name() == row.heater);
        CHECK(hw.chamber_diagnostics_object() == row.diagnostics);

        json frame;
        client.register_notify_update([&frame](const json& notification) {
            auto params = notification.find("params");
            if (params != notification.end() && params->is_array() && !params->empty()) {
                frame = (*params)[0];
            }
        });
        MoonrakerClientMockTestAccess::dispatch_initial_state(client);
        REQUIRE(frame.is_object());
        for (const auto& object : row.frame_objects) {
            CAPTURE(object);
            CHECK(frame.contains(object));
        }
    }
}
