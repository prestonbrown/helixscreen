// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/// @file test_rediscovery_fingerprint.cpp
/// @brief Fingerprint stability across a re-discovery on the SAME connection.
///
/// notify_klippy_ready re-triggers the full discovery pass unconditionally
/// (moonraker_client.cpp, "Klippy ready" -> invoke_connected_callback). That
/// replay is meant to be absorbed by the hw_changed fingerprint gate in
/// Application::on_discovery_complete (#1117), which skips LED chip
/// population, printer-type auto-detect, heater-role heal + config save, the
/// validator toast, the targeted reconfig wizard, and telemetry snapshots
/// whenever the hardware shape is unchanged.
///
/// The gate only works if compute_hardware_fingerprint() returns the SAME
/// value for two discovery passes over identical Moonraker responses. Every
/// case in test_hardware_fingerprint.cpp builds a PrinterDiscovery by hand, so
/// none of them exercise the real sequence -- they would stay green even if
/// the live pipeline produced a different fingerprint on every replay.
///
/// This drives MoonrakerDiscoverySequence itself, repeatedly, in one process,
/// with no disconnect in between -- which is exactly what a klippy restart
/// looks like (a klippy restart does not drop the WebSocket, so neither
/// clear_cache() nor reset_identified() runs between passes).

#include "../lvgl_test_fixture.h"
#include "hardware_fingerprint.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

/// Exposes the REAL discovery sequence. MoonrakerClientMock overrides
/// discover_printer() with mock logic; this reaches past it to
/// MoonrakerClient::discover_printer -> discovery_.start(), while send_jsonrpc()
/// still resolves through the mock's method handler registry.
/// Same approach as TestDiscoveryClient in test_discovery_klippy_gate.cpp.
class RediscoveryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    void discover_printer_real(helix::SharedCallback<void()> on_complete,
                               helix::SharedCallback<void(const std::string&)> on_error) {
        MoonrakerClient::discover_printer(std::move(on_complete), std::move(on_error));
    }
};

/// What one discovery pass produced, captured from the on_discovery_complete
/// callback -- the same value Application::on_discovery_complete fingerprints.
struct Pass {
    bool completed = false;
    bool errored = false;
    std::string error_reason;
    size_t fingerprint = 0;
    helix::PrinterDiscovery hw;
};

Pass run_pass(RediscoveryClient& client) {
    Pass p;
    client.set_on_discovery_complete([&p](const helix::PrinterDiscovery& hw,
                                          const nlohmann::json& /*initial_status*/, uint64_t) {
        p.hw = hw;
        p.fingerprint = helix::compute_hardware_fingerprint(hw);
    });
    client.discover_printer_real([&p]() { p.completed = true; },
                                 [&p](const std::string& reason) {
                                     p.errored = true;
                                     p.error_reason = reason;
                                 });
    return p;
}

} // namespace

TEST_CASE("Re-discovery on the same connection keeps the hardware fingerprint stable",
          "[discovery][hardware_fingerprint][rediscovery]") {
    LVGLTestFixture fixture;

    helix::testing::ShutdownFirst<RediscoveryClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    // No disconnect between the passes: the WebSocket-connect discovery, then a
    // notify_klippy_ready replay.
    Pass p1 = run_pass(client);
    Pass p2 = run_pass(client);
    INFO("pass1 " << p1.error_reason << " pass2 " << p2.error_reason);
    REQUIRE(p1.completed);
    REQUIRE(p2.completed);

    // An empty PrinterDiscovery would hash identically every time and prove nothing.
    REQUIRE(p1.hw.printer_objects().size() > 5);
    REQUIRE_FALSE(p1.hw.heaters().empty());

    // The mock answers printer.objects.list from the very PrinterDiscovery the sequence
    // overwrites, so identical input across the passes is proved, not assumed.
    REQUIRE(p1.hw.printer_objects() == p2.hw.printer_objects());

    // Same hardware in, same fingerprint out; otherwise hw_changed is true on every
    // klippy_ready replay and the #1117 gate is inert.
    REQUIRE(p1.fingerprint == p2.fingerprint);
}
