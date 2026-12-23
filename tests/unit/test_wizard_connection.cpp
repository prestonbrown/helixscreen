// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "utils/network_validation.h"

#include <string>

#include "../catch_amalgamated.hpp"

TEST_CASE("Wizard Connection: host validation", "[wizard][connection][validation][security]") {
    struct Row {
        std::string input;
        bool valid;
    };
    const std::string label(63, 'a');
    const std::string four = std::string(61, 'a') + "." + std::string(61, 'a') + "." +
                             std::string(61, 'a') + "." + std::string(61, 'a'); // 247 chars
    const Row rows[] = {
        {"192.168.1.1", true},
        {"255.255.255.255", true},
        {"0.0.0.0", true},
        {"256.1.1.1", false},
        {"192.168.1", false},
        {"192.168.1.1.1", false},
        {"192.168.-1.1", false},
        {"192.168..1", false},
        {".192.168.1.1", false},
        {"192.168.1.1.", false},
        {"localhost", true},
        {"a", true},
        {"PRINTER", true},
        {"3d-printer-01", true},
        {"my-printer.local", true},
        {"sub.domain.example.com", true},
        {"", false},
        {" ", false},
        {"printer ", true}, // trimmed
        {" printer", true},
        {"my printer", false},
        {"printer!", false},
        {"printer@local", false},
        {"printer#1", false},
        {"-printer", false},
        {"printer-", false},
        {"printer..local", false},
        {".printer", false},
        {"printer.", false},
        {label, true},
        {label + "a", false},
        {four, true},
        {four + "xxxxxx", false},
        // Shell, path, escape and markup injection.
        {"192.168.1.1; rm -rf /", false},
        {"localhost && echo hacked", false},
        {"printer.local | cat /etc/passwd", false},
        {"192.168.1.1`whoami`", false},
        {"$(reboot)", false},
        {"printer.local\"; DROP TABLE users; --", false},
        {"../../../etc/passwd", false},
        {"\\\\attacker\\share", false},
        {"printer.local%00", false},
        {"printer.local%0A", false},
        {"<script>alert('xss')</script>", false},
        {"192.168.1.1\"><script>alert(1)</script>", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.input);
        CHECK(is_valid_ip_or_hostname(row.input) == row.valid);
    }
}

// A factory reset or --wizard re-run persists an empty moonraker_host, which must read as "not
// configured": localhost, except on Android where Moonraker is always remote.
TEST_CASE("Wizard Connection: default host resolution", "[wizard][connection][prefill]") {
    struct Row {
        const char* stored;
        bool android;
        const char* expected;
    };
    const Row rows[] = {
        {"", false, "127.0.0.1"},
        {"   ", false, "127.0.0.1"},
        {"", true, ""},
        {"192.168.1.50", false, "192.168.1.50"},
        {"printer.local", false, "printer.local"},
        {"192.168.1.50", true, "192.168.1.50"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.stored, row.android);
        CHECK(helix::resolve_moonraker_host_default(row.stored, row.android) == row.expected);
    }
}
