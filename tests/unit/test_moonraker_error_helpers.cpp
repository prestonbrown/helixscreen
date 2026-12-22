// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/api/moonraker_api_internal.h"

#include "../catch_amalgamated.hpp"

using namespace moonraker_internal;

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
