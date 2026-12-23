// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/api/moonraker_api_internal.h"
#include "hv/requests.h"

#include <memory>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace moonraker_internal;

TEST_CASE("handle_http_response reports success or the error type for the status", "[api][http]") {
    using Type = MoonrakerErrorType;
    const struct {
        const char* name;
        int status; // 0: no response at all
        int expected;
        int also_expected; // nonzero: call the list overload with both
        std::optional<Type> error;
    } rows[] = {
        {"no response", 0, 200, 0, Type::CONNECTION_LOST},
        {"no response, list", 0, 200, 206, Type::CONNECTION_LOST},
        {"200", 200, 200, 0, std::nullopt},
        {"expected 201", 201, 201, 0, std::nullopt},
        {"200 of 200 or 206", 200, 200, 206, std::nullopt},
        {"206 of 200 or 206", 206, 200, 206, std::nullopt},
        {"404 of 200 or 206", 404, 200, 206, Type::FILE_NOT_FOUND},
        {"404", 404, 200, 0, Type::FILE_NOT_FOUND},
        {"401", 401, 200, 0, Type::PERMISSION_DENIED},
        {"403", 403, 200, 0, Type::PERMISSION_DENIED},
        {"500", 500, 200, 0, Type::UNKNOWN},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::shared_ptr<HttpResponse> resp;
        if (row.status != 0) {
            resp = std::make_shared<HttpResponse>();
            resp->status_code = static_cast<http_status>(row.status);
        }
        auto handle = [&](const MoonrakerAPI::ErrorCallback& cb) {
            return row.also_expected != 0
                       ? handle_http_response(resp, "test_method", cb,
                                              {row.expected, row.also_expected})
                       : handle_http_response(resp, "test_method", cb, row.expected);
        };
        std::optional<MoonrakerError> captured;
        const bool ok = handle([&](const MoonrakerError& e) { captured = e; });

        CHECK(ok == !row.error);
        REQUIRE(captured.has_value() == row.error.has_value());
        if (captured) {
            CHECK(captured->type == *row.error);
            CHECK(captured->method == "test_method");
            if (row.status != 0) {
                CHECK(captured->code == row.status);
            } else {
                CHECK(captured->message.find("No response") != std::string::npos);
            }
        }
        CHECK(handle(nullptr) == ok); // no callback is safe
    }
}
