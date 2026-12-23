// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spoolman_setup.h"

#include "../catch_amalgamated.hpp"

using helix::ui::SpoolmanSetup;

TEST_CASE("SpoolmanSetup::validate_host", "[spoolman_setup]") {
    const std::pair<const char*, bool> rows[] = {{"192.168.1.100", true}, {"spoolman.local", true},
                                                 {"my-server", true},     {"", false},
                                                 {"   ", false},          {"\t", false}};
    for (const auto& [host, valid] : rows) {
        CAPTURE(host);
        CHECK(SpoolmanSetup::validate_host(host) == valid);
    }
}

TEST_CASE("SpoolmanSetup::parse_url_components", "[spoolman_setup]") {
    struct Row {
        const char* url;
        const char* host;
        const char* port;
    };
    const Row rows[] = {
        {"http://spoolman.local:8080", "spoolman.local", "8080"},
        {"http://spoolman.local", "spoolman.local", "7912"},
        {"http://192.168.1.100:7912/api/v1/health", "192.168.1.100", "7912"},
        {"192.168.1.100:7912", "192.168.1.100", "7912"},
        {"", "", "7912"},
    };
    for (const Row& r : rows) {
        CAPTURE(r.url);
        const auto [host, port] = SpoolmanSetup::parse_url_components(r.url);
        CHECK(host == r.host);
        CHECK(port == r.port);
    }
}
