// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_api_exclude_object.cpp
 * @brief MoonrakerAPI::exclude_object() validation and the G-code it sends
 *
 * SECURITY CRITICAL: an object name comes from the sliced file, and these keep a
 * malicious one from executing arbitrary G-code through EXCLUDE_OBJECT.
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../lvgl_test_fixture.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A connected mock client, which records every script sent through it.
class ExcludeObjectFixture : public LVGLTestFixture {
  public:
    ExcludeObjectFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        // Subjects start at SHUTDOWN, and execute_gcode() refuses while halted.
        state.set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
    }

    ~ExcludeObjectFixture() {
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    void exclude(const std::string& name) {
        success_called = false;
        error_called = false;
        captured_error = MoonrakerError();
        mock_client.clear_gcode_script_history();
        api->exclude_object(
            name, [this]() { success_called = true; },
            [this](const MoonrakerError& err) {
                error_called = true;
                captured_error = err;
            });
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

    bool success_called = false;
    bool error_called = false;
    MoonrakerError captured_error;
};

} // namespace

TEST_CASE_METHOD(ExcludeObjectFixture, "exclude_object refuses unsafe names and sends nothing",
                 "[security][injection][print][exclude_utf8]") {
    using std::string_literals::operator""s;
    const std::string names[] = {
        // Line and command separators, control and shell characters.
        "Part_1\nG28\n", "Part\n1", "Part_1\rG28", "Part_1 ; G28 ;", "Part;1", "Part_1\0G28"s,
        "Part_1\x01\x02", "Part&1", "Part|1", "Part`whoami`", "Part$HOME",
        // Whitespace would smuggle extra G-code parameters.
        "Part 1", "Part\t1", "   ", "",
        // Malformed UTF-8 cannot be serialized into the JSON-RPC request.
        "Part\x80",             // lone continuation byte
        "Part\xE6\xB5",         // truncated sequence
        "Part\xE6;G28",         // lead byte followed by ASCII
        "Part\xE0\x82\xA9",     // overlong encoding
        "Part\xED\xA0\x80",     // UTF-16 surrogate half
        "Part\xF4\x90\x80\x80", // above U+10FFFF
        "Part\xC2\x85G28",      // C1 control, U+0085 NEXT LINE
        "Part\xE2\x80\xA8G28",  // U+2028 LINE SEPARATOR
        // Unicode whitespace Klipper strips or splits on.
        "Part\xC2\xA0",             // U+00A0
        "Part\xE1\x9A\x80x",        // U+1680
        "Part\xE1\xA0\x8Ex",        // U+180E
        "Part\xE2\x80\x80x",        // U+2000
        "Part\xE2\x80\x8Ax",        // U+200A
        "Part\xE2\x80\xA9x",        // U+2029
        "Part\xE2\x80\xAFx",        // U+202F
        "Part\xE2\x81\x9Fx",        // U+205F
        "\xE6\xB5\x8B\xE3\x80\x80", // ends in U+3000 IDEOGRAPHIC SPACE
    };
    for (const std::string& name : names) {
        CAPTURE(name);
        exclude(name);
        REQUIRE(error_called);
        CHECK_FALSE(success_called);
        CHECK(captured_error.type == MoonrakerErrorType::VALIDATION_ERROR);
        CHECK(captured_error.method == "exclude_object");
        CHECK(captured_error.message.find("unsafe characters") != std::string::npos);
        CHECK(mock_client.gcode_script_history().empty());
    }
    REQUIRE_NOTHROW(api->exclude_object("Part\n1", nullptr, nullptr));
}
