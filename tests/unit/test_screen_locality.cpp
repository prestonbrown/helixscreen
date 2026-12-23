// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "screen_locality.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

TEST_CASE("screen_locality_for_host reports local only for loopback", "[telemetry][locality]") {
    struct Row {
        const char* host;
        const char* locality;
    };
    const Row rows[] = {
        {"localhost", "local"},
        {"127.0.0.1", "local"},
        {"::1", "local"},
        // TEST-NET-1 (RFC 5737): never assigned to a real interface.
        {"192.0.2.1", "remote"},
        // An unconfigured host is no evidence of co-location; "local" would inflate
        // the statistic this field measures.
        {"", "remote"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.host);
        CHECK(std::strcmp(helix::screen_locality_for_host(row.host), row.locality) == 0);
    }
}
