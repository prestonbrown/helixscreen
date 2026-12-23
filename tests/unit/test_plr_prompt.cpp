// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/ui/print/ui_plr_prompt.h"
#include "plr_backend.h"

#include "../catch_amalgamated.hpp"

using helix::ui::plr_prompt_body;

TEST_CASE("plr_prompt_body names the file, else falls back to the generic body", "[plr][prompt]") {
    struct Row {
        const char* path;
        const char* with_file;
        const char* generic;
        const char* expected;
    };
    const Row rows[] = {
        {"gcodes/sub/Benchy.gcode", "Resume {}?", "generic", "Resume Benchy?"},
        {"3DBenchy.gco", "Resume {}?", "generic", "Resume 3DBenchy?"},
        {"", "Resume {}?", "generic body", "generic body"},
        {"part.gcode", nullptr, "generic body", "generic body"},
        {"", "Resume {}?", nullptr, ""},
        // fmt::format throws here; nothing may reach the LVGL C frame.
        {"part.gcode", "broken {", "safe fallback", "safe fallback"},
        {".gcode", "Resume {}?", "generic", "Resume .gcode?"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.path, row.expected);
        CHECK(plr_prompt_body(row.path, row.with_file, row.generic) == row.expected);
    }
}
