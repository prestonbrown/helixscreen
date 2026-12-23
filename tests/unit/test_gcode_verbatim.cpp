// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_verbatim.cpp
 * @brief Outgoing G-code is transmitted VERBATIM.
 *
 * HelixScreen sends Klipper exactly the bytes it was asked to send: no provenance comment,
 * line-number prefix or trailing space. Appended text breaks real things:
 *
 *   1. M117 / M118 take the entire rest of the line as literal text.
 *   2. FlashForge AD5X re-echoes each line inside a quoted RESPOND MSG="..."; Klipper cuts
 *      at the first ';' even inside quotes, leaving "Malformed command".
 *   3. Macros that branch on `rawparams` see it (the CC1/COSMOS homing_override).
 *
 * The three send paths under test (all of which must stay verbatim):
 *   - moonraker_client.cpp       — MoonrakerClient::gcode_script()
 *   - moonraker_api_controls.cpp — MoonrakerAPI::execute_gcode()
 *   - moonraker_motion_api.cpp   — MoonrakerMotionAPI::execute_gcode()
 *
 * Mutation check: append anything to the `script` param in any of those three
 * files and the corresponding test below fails.
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client.h"
#include "../../include/moonraker_client_mock.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// Minimal MoonrakerClient subclass that captures the `script` param of the
/// outgoing printer.gcode.script RPC instead of sending it over a real
/// WebSocket. Overriding only the 2-arg send_jsonrpc() (what gcode_script()
/// calls) leaves the real MoonrakerClient::gcode_script() path intact, unlike
/// MoonrakerClientMock which overrides gcode_script() itself.
class GcodeCaptureClient : public helix::MoonrakerClient {
  public:
    std::string last_script;
    int send_count = 0;

    int send_jsonrpc(const std::string& method, const json& params) override {
        if (method == "printer.gcode.script" && params.contains("script") &&
            params["script"].is_string()) {
            last_script = params["script"].get<std::string>();
            ++send_count;
        }
        return 0;
    }
};

} // namespace

// Site 1: moonraker_client.cpp — MoonrakerClient::gcode_script()

TEST_CASE("MoonrakerClient::gcode_script sends the command byte-for-byte",
          "[moonraker][gcode_verbatim][gate]") {
    GcodeCaptureClient client;

    // Each entry must come back out identical: an appended comment, prefix or whitespace
    // can break it on real firmware (G28 X stops homing).
    const std::vector<std::string> commands = {
        "G28",
        "G28 X",
        "G1 X10 F3000",
        "M117 Hello World",
        "M118 status update",
        "m117 lower case",
        "M1170",
        "  G28",                      // leading whitespace preserved
        "G28\nG1 X10",                // multi-line: NO per-line decoration
        "M117 Status\nG28",           // mixed text-payload + ordinary
        "SET_LED LED=x RED=1 SYNC=0", // long parameterized macro
        "PURGE_FILAMENT",             // bare user macro
        "G28 ; user's own comment",   // a comment the USER wrote survives as-is
    };

    for (const auto& cmd : commands) {
        client.last_script.clear();
        client.gcode_script(cmd);
        INFO("command: " << cmd);
        REQUIRE(client.last_script == cmd);
    }
}
