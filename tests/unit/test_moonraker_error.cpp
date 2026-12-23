// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/api/moonraker_api_internal.h"
#include "moonraker_error.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace moonraker_internal;

TEST_CASE("Klipper and firmware error text becomes the friendly message",
          "[moonraker][error][firmware_error_envelope]") {
    enum class Via { Extract, FromJsonRpc, JsonRpcError, ErrorLine };
    const struct {
        const char* name;
        Via via;
        const char* raw;
        const char* friendly;
    } rows[] = {
        {"Python dict repr", Via::Extract,
         "{'error': 'WebRequestError', 'message': 'Must home axis first'}", "Must home axis first"},
        {"JSON, space after the colon", Via::Extract,
         R"({"error": "WebRequestError", "message": "Must home axis first"})",
         "Must home axis first"},
        {"JSON, no space", Via::Extract,
         R"({"error":"WebRequestError","message":"Must home axis first"})", "Must home axis first"},
        {"plain text", Via::Extract, "Some plain error text", "Some plain error text"},
        {"empty", Via::Extract, "", ""},
        {"Creality msg key", Via::Extract,
         R"({"code":"key69", "msg": "The value 'chamber' is not valid for HEATER", "values": ["chamber", "HEATER"]})",
         "The value 'chamber' is not valid for HEATER"},
        {"coded envelope inside other text", Via::Extract,
         R"(Error executing script X: {"coded": "0001-0531-0000-0005", "msg":"Printer is not idle", "action":"none"} (line 4))",
         "Error executing script X: Printer is not idle (line 4)"},
        {"escaped quote in msg", Via::Extract,
         R"({"code":"key12","msg":"Heater \"extruder\" not heating"})",
         R"(Heater "extruder" not heating)"},
        {"message beats msg", Via::Extract, R"({"msg":"raw detail","message":"friendly summary"})",
         "friendly summary"},
        {"repr wrapping an envelope with escaped single quotes", Via::Extract,
         R"({'error': 'x', 'message': '{"coded": "1", "msg":"Lost communication with MCU \'e0\'"}'})",
         "Lost communication with MCU 'e0'"},
        {"JSON wrapping an escaped envelope", Via::Extract,
         R"({"error": "x", "message": "{\"coded\": \"1\", \"msg\":\"Lost communication\"}"})",
         "Lost communication"},
        {"escaped quotes in message", Via::Extract, R"({"error":"x","message":"say \"hi\" twice"})",
         R"(say "hi" twice)"},
        {"RPC error holding a repr", Via::FromJsonRpc,
         "{'error': 'WebRequestError', 'message': 'Must home axis first'}", "Must home axis first"},
        {"RPC error holding plain text", Via::FromJsonRpc, "Method not found", "Method not found"},
        {"RPC error holding a coded envelope", Via::FromJsonRpc,
         R"({"coded":"0001-0531-0000-0005","msg":"Printer is not idle","action":"none"})",
         "Printer is not idle"},
        {"raw line holding an envelope", Via::JsonRpcError,
         R"({"code":"key9001","msg":"Heater extruder not heating"})",
         "Heater extruder not heating"},
        {"raw line holding a wrapped envelope", Via::JsonRpcError,
         R"({'error': 'WebRequestError', 'message': '{"coded": "0003-0522-0002-0008", "msg":"Lost communication with MCU e0"}'})",
         "Lost communication with MCU e0"},
        {"!! before an envelope", Via::ErrorLine,
         R"(!! {"coded": "0003-0522-0002-0008", "msg":"Lost communication with MCU 'e0'"})",
         "Lost communication with MCU 'e0'"},
        {"Error: prefix", Via::ErrorLine, "Error:  Must home axis first", "Must home axis first"},
        {"!! before JSON", Via::ErrorLine,
         R"(!! {"error": "WebRequestError", "message": "Probe triggered prior to movement"})",
         "Probe triggered prior to movement"},
        {"line with no prefix", Via::ErrorLine, "plain text", "plain text"},
        {"both prefixes", Via::ErrorLine, "!! Error: foo", "foo"},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        switch (r.via) {
        case Via::Extract:
            CHECK(MoonrakerError::extract_friendly_message(r.raw) == r.friendly);
            break;
        case Via::FromJsonRpc: {
            auto err = MoonrakerError::from_json_rpc({{"code", -32603}, {"message", r.raw}},
                                                     "printer.gcode.script");
            CHECK(err.message == r.friendly);
            CHECK(err.method == "printer.gcode.script");
            CHECK(err.code == -32603);
            break;
        }
        case Via::JsonRpcError:
            CHECK(MoonrakerError::json_rpc_error("PID_CALIBRATE", r.raw).message == r.friendly);
            break;
        case Via::ErrorLine:
            CHECK(MoonrakerError::friendly_error_line(r.raw) == r.friendly);
            break;
        }
    }
}

TEST_CASE("from_json_rpc types an error by its code, then its words", "[moonraker][error]") {
    const struct {
        int code;
        const char* message;
        MoonrakerErrorType type;
    } rows[] = {
        {-32601, "Method not found", MoonrakerErrorType::VALIDATION_ERROR},
        {503, "Klippy host not ready", MoonrakerErrorType::NOT_READY},
        {404, "File not found: gcodes/a.gcode", MoonrakerErrorType::FILE_NOT_FOUND},
        {-32603, "Must home axis first", MoonrakerErrorType::JSON_RPC_ERROR},
    };
    for (const auto& r : rows) {
        CAPTURE(r.code, r.message);
        CHECK(MoonrakerError::from_json_rpc({{"code", r.code}, {"message", r.message}}, "m").type ==
              r.type);
    }
}

TEST_CASE("report_http_error status code mapping", "[moonraker][error][http]") {
    const struct {
        int status;
        MoonrakerErrorType type;
    } rows[] = {
        {404, MoonrakerErrorType::FILE_NOT_FOUND},
        {403, MoonrakerErrorType::PERMISSION_DENIED},
        {502, MoonrakerErrorType::UNKNOWN},
    };
    for (const auto& r : rows) {
        CAPTURE(r.status);
        MoonrakerError captured;
        report_http_error([&](const MoonrakerError& e) { captured = e; }, r.status, "download_file",
                          "reason");
        CHECK(captured.type == r.type);
        CHECK(captured.code == r.status);
        CHECK(captured.method == "download_file");
        CHECK(captured.message.find(std::to_string(r.status)) != std::string::npos);
    }
}

TEST_CASE("json_string_list_or normalizes filament type formats", "[moonraker][helpers]") {
    const struct {
        const char* input;
        const char* expected;
    } rows[] = {
        {R"({"filament_type":"PLA;PLA;ASA;PETG"})", "PLA;PLA;ASA;PETG"},
        {R"({"filament_type":"PLA"})", "PLA"},
        {R"({"filament_type":["PLA","PLA","ASA","PETG"]})", "PLA;PLA;ASA;PETG"},
        {R"({"filament_type":["ABS"]})", "ABS"},
        {R"({"filament_type":"[\"PLA\", \"PLA\", \"ASA\"]"})", "PLA;PLA;ASA"},
        {R"({"filament_type":"[not valid json"})", "[not valid json"},
        {R"({"filament_type":["PLA",42,"ASA",null,"PETG"]})", "PLA;ASA;PETG"},
        {R"({"filament_type":""})", ""},
        {R"({"filament_type":[]})", ""},
        {R"({"filament_type":null})", ""},
        {R"({"filament_type":42})", ""},
        {R"({"other":"value"})", ""},
    };
    for (const auto& r : rows) {
        CAPTURE(r.input);
        CHECK(json_string_list_or(json::parse(r.input), "filament_type") == r.expected);
    }
}
