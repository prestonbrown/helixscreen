// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "error_classify.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "rpc_error_correlation.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// Every jog the app sends is a multi-line script, so the mock has to report a failing
// middle line the way Moonraker does, or a mock run shows an empty or doubled toast.
TEST_CASE("MoonrakerClientMock multi-line script surfaces the failing line's error",
          "[api][movement][errors][mock_fidelity]") {
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    mock.connect("ws://mock/websocket", []() {}, []() {});
    helix::rpc_error_correlation::clear_for_test();
    mock.gcode_script("G28"); // home -> X=0

    // Relative +400 from X=0 lands beyond the Voron 2.4 X maximum of 250
    const json params = {{"script", "G91\nG0 X400 F6000\nG90"}};

    // With no error callback nobody surfaces it, so the `!!` toast must stay
    mock.send_jsonrpc("printer.gcode.script", params, [](json) {}, nullptr);
    CHECK_FALSE(
        helix::rpc_error_correlation::was_recently_handled("Move out of range: X=400.000000"));

    bool success_called = false;
    MoonrakerError captured;
    mock.send_jsonrpc(
        "printer.gcode.script", params, [&success_called](json) { success_called = true; },
        [&captured](const MoonrakerError& err) { captured = err; });

    CHECK_FALSE(success_called);
    // The trailing G90 must not erase the failing G0's error
    CHECK(captured.message.find("out of range") != std::string::npos);
    CHECK(captured.message.find("X=") != std::string::npos);
    CHECK(captured.message.rfind("!!", 0) != 0);
    CHECK(captured.user_message() == captured.message);

    // The router deduplicates by exact text: what it derives from the `!!` line has
    // to equal the message recorded here
    helix::ClassifyContext ctx;
    auto ev = helix::error_classify::classify("!! Move out of range: X=400.000000", ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->raw_detail == captured.message);
    CHECK(helix::rpc_error_correlation::was_recently_handled(ev->raw_detail));

    mock.stop_temperature_simulation();
    mock.disconnect();
    helix::rpc_error_correlation::clear_for_test();
}
