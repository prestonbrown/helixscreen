// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "firmware_error_envelope.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::decode_firmware_error_text;
using helix::find_firmware_error_envelope;
using helix::FirmwareCodeScheme;

TEST_CASE("an error envelope is found by its code key and replaced by its message",
          "[firmware_error_envelope]") {
    constexpr auto kTable = FirmwareCodeScheme::ErrorTable;
    constexpr auto kOpaque = FirmwareCodeScheme::Opaque;
    struct Row {
        const char* text;
        const char* code; // nullptr where the text holds no envelope
        FirmwareCodeScheme scheme;
        const char* shown; // nullptr where the text is shown as it came
    };
    const Row rows[] = {
        // webhooks.state_message on a Snapmaker U1 after an MCU disconnect.
        {R"({"coded": "0003-0522-0002-0008", "oneshot": 0, "msg":"Lost communication with MCU 'e0'"})"
         "\nOnce the underlying issue is corrected, use the\n"
         "\"FIRMWARE_RESTART\" command to reset the firmware, reload the\n"
         "config, and restart the host software.\n"
         "Printer is shutdown\n",
         "0003-0522-0002-0008", kOpaque,
         "Lost communication with MCU 'e0'\nOnce the underlying issue is corrected, use the\n"
         "\"FIRMWARE_RESTART\" command to reset the firmware, reload the\n"
         "config, and restart the host software.\n"
         "Printer is shutdown\n"},
        {R"({"code":"key849","msg":"retrude error, failed to exit connections","values":[1,"A"]})",
         "key849", kTable, "retrude error, failed to exit connections"},
        // Klipper's emit bang goes, the prose before it stays.
        {R"(Internal error during connect: !{"code":"key298","msg":"MCU rpi is shutdown"})",
         "key298", kTable, "Internal error during connect: MCU rpi is shutdown"},
        {R"(Error running X: {"coded":"0001-0531","msg":"Printer is not idle"} (gcode line 42))",
         "0001-0531", kOpaque, "Error running X: Printer is not idle (gcode line 42)"},
        {R"({ "code" :  "key12" , "msg" : "Heater not heating" })", "key12", kTable,
         "Heater not heating"},
        {R"(x {"coded":"0003-0001","msg":"bad {value} \"q\" }"} tail)", "0003-0001", kOpaque,
         R"(x bad {value} "q" } tail)"},
        {R"({"a":1} then {"code":"key9001","msg":"MCU shutdown"})", "key9001", kTable,
         R"({"a":1} then MCU shutdown)"},
        {R"({"code":"E0011","msg":"Nozzle clogged"})", "E0011", kOpaque, "Nozzle clogged"},
        // The table has wording for its code, but with no msg nothing replaces the object.
        {R"({"code":"key849","values":[1,"B"]})", "key849", kTable, nullptr},
        {R"({"wrapper": {"coded":"0001","msg":"m"}} {"coded":"0002","msg":"n"})", "0002", kOpaque,
         R"({"wrapper": {"coded":"0001","msg":"m"}} n)"},
        {R"(pre {"wrapper": {"coded":"0001","msg":"m"}} post)", nullptr, kOpaque, nullptr},
        {R"(Internal error: {"code":"key298, "msg":"broken"})", nullptr, kOpaque, nullptr},
        {R"({"code":"key1", "msg":"No active exception to reraise)", nullptr, kOpaque, nullptr},
        {R"({"coded":"0001-0531","action":"none"})", nullptr, kOpaque, nullptr},
        {R"({"coded":"0001-0531","msg":42})", nullptr, kOpaque, nullptr},
        {R"({"code":"E0011","values":[1]})", nullptr, kOpaque, nullptr},
        {R"(result {"error":"WebRequestError","msg":"hello"} end)", nullptr, kOpaque, nullptr},
        // A numeric code is a JSON-RPC error object.
        {R"({"code":-32601,"msg":"x"})", nullptr, kOpaque, nullptr},
        {"Must home axis first", nullptr, kOpaque, nullptr},
        {"{}", nullptr, kOpaque, nullptr},
        {"", nullptr, kOpaque, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.text);
        const auto env = find_firmware_error_envelope(row.text);
        REQUIRE(env.has_value() == (row.code != nullptr));
        if (env) {
            CHECK(env->code == row.code);
            CHECK(env->scheme == row.scheme);
        }
        CHECK(decode_firmware_error_text(row.text) == (row.shown ? row.shown : row.text));
    }
    CHECK(find_firmware_error_envelope(rows[1].text)->values_json == R"([1,"A"])");
}
