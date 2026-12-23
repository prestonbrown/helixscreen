// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/main/console_command.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

#include "firmware/helixscreen-esp32/main/console_command.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("Console command grammar", "[esp32][console]") {
    struct Row {
        const char* line;
        console_cmd_kind kind;
        int a;
        int b;
    };
    const Row rows[] = {
        {"snap", CONSOLE_CMD_SNAP, 0, 0},
        {"notes", CONSOLE_CMD_NOTES, 0, 0},
        {"stack", CONSOLE_CMD_STACK, 0, 0},
        {"tap 208 110", CONSOLE_CMD_TAP, 208, 110},
        {"tap  0   32767", CONSOLE_CMD_TAP, 0, 32767},
        {"down 518 271", CONSOLE_CMD_DOWN, 518, 271},
        {"up", CONSOLE_CMD_UP, 0, 0},
        {"snapline 1234", CONSOLE_CMD_SNAPLINE, 1234, 0},
        {"snapline 0", CONSOLE_CMD_SNAPLINE, 0, 0},
        {"snapline 2147483647", CONSOLE_CMD_SNAPLINE, 2147483647, 0},
        {"ota stable", CONSOLE_CMD_OTA, 0, 0},
        {"ota beta", CONSOLE_CMD_OTA, 1, 0},
        {"ota dev", CONSOLE_CMD_OTA, 2, 0},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        const console_cmd cmd = console_parse_line(row.line);
        REQUIRE(cmd.kind == row.kind);
        CHECK(cmd.a == row.a);
        if (row.b != 0) {
            CHECK(cmd.b == row.b);
        }
    }

    // Trailing or doubled spaces, bad arguments and out-of-range numbers are no command.
    for (const char* line : {"",
                             "snap ",
                             "stacks",
                             "snapfoo 1",
                             "\x01\xff",
                             "up ",
                             "down 1",
                             "down 1 2 3",
                             "down 1 32768",
                             "tap",
                             "tap 1",
                             "tap 1 2 3",
                             "tap 1 2x",
                             "tap x 2",
                             "tap1 2",
                             "tap -1 5",
                             "tap +1 5",
                             "tap 1 -5",
                             "tap 32768 1",
                             "tap 1 32768",
                             "snapline",
                             "snapline ",
                             "snapline x",
                             "snapline5",
                             "snapline 5 ",
                             "snapline -1",
                             "snapline 2147483648",
                             "snapline 99999999999999999999",
                             "ota",
                             "ota ",
                             "ota alpha",
                             "ota dev ",
                             "ota  dev",
                             "otadev"}) {
        INFO(line);
        CHECK(console_parse_line(line).kind == CONSOLE_CMD_NONE);
    }
}
