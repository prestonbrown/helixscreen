// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// Test Fixtures

/**
 * @brief Test fixture for MoonrakerAPI domain operations with mock client
 *
 * Uses MoonrakerClientMock to provide hardware discovery data for testing
 * the domain service operations.
 */
class MoonrakerAPIDomainTestFixture : public LVGLTestFixture {
  public:
    MoonrakerAPIDomainTestFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        // Initialize printer state
        state.init_subjects(false);

        // Connect mock client (required for discovery)
        mock_client.connect("ws://mock/websocket", []() {}, []() {});

        api = std::make_unique<MoonrakerAPI>(mock_client, state);

        // Run discovery, then hand the hardware to the API as Application does
        mock_client.discover_printer(
            [this]() { helix::writable_hardware(*api) = mock_client.hardware(); });
    }

    ~MoonrakerAPIDomainTestFixture() {
        // Drain while `state` is still alive — discover_printer() in the ctor
        // leaves PrinterCapabilitiesState's deferred setters queued (#1166).
        helix::ui::UpdateQueue::instance().drain_until_empty();

        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
};

TEST_CASE_METHOD(MoonrakerAPIDomainTestFixture,
                 "bed-mesh presence reads Klipper's empty mesh as absent",
                 "[bed_mesh][print_start]") {
    std::vector<bool> verdicts;
    api->set_bed_mesh_presence_observer([&verdicts](bool present) { verdicts.push_back(present); });

    mock_client.dispatch_status_update(
        {{"bed_mesh", {{"probed_matrix", {{0.1, 0.2}, {0.3, 0.4}}}}}});
    // What Klipper and Kalico publish after BED_MESH_CLEAR.
    mock_client.dispatch_status_update(
        {{"bed_mesh", {{"probed_matrix", nlohmann::json::array({nlohmann::json::array()})}}}});

    CHECK(verdicts == std::vector<bool>{true, false});
    api->set_bed_mesh_presence_observer(nullptr);
}
