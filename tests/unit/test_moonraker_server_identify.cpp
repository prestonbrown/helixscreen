// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// server.connection.identify lets Moonraker send this client notifications such
// as notify_filelist_changed.

#include "../../include/moonraker_client_mock.h"
#include "../../include/moonraker_discovery_sequence.h"
#include "../helix_test_fixture.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Counts server.connection.identify sends while still serving them through the
/// mock's real handler registry, so the response the discovery sequence parses is
/// the same one every other test sees.
class IdentifyCountingClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == "server.connection.identify") {
            ++identify_calls;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    int identify_calls = 0;
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "MoonrakerClient identification state tracking",
                 "[moonraker][connection][identify][state]") {
    // Drive MoonrakerDiscoverySequence directly rather than the mock's
    // discover_printer() override, which bypasses the identify step entirely.
    // start() is the only code that ever sets identified_, and its short-circuit
    // is the reason the flag exists: re-identifying an already-identified
    // connection makes Moonraker answer "Connection already identified".
    helix::testing::ShutdownFirst<IdentifyCountingClient> mock(
        MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerDiscoverySequence discovery(mock);

    mock.connect("ws://mock/websocket", []() {}, []() {});
    REQUIRE_FALSE(discovery.is_identified());

    discovery.start([]() {}, [](const std::string&) {});
    REQUIRE(mock.identify_calls == 1);
    REQUIRE(discovery.is_identified());

    // Wizard-tests-then-finishes, or any rediscovery, sends no second identify
    discovery.start([]() {}, [](const std::string&) {});
    REQUIRE(mock.identify_calls == 1);

    // MoonrakerClient calls this on every disconnect: a new WebSocket is a new
    // Moonraker connection and must identify again
    discovery.reset_identified();
    REQUIRE_FALSE(discovery.is_identified());
    discovery.start([]() {}, [](const std::string&) {});
    REQUIRE(mock.identify_calls == 2);
    REQUIRE(discovery.is_identified());

    mock.stop_temperature_simulation();
    mock.disconnect();
}
