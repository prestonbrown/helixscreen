// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/ui/print/ui_plr_prompt.h"
#include "plr_backend.h"

#include "../catch_amalgamated.hpp"

using helix::ui::plr_prompt_body;
using helix::ui::show_plr_recovery_prompt;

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

TEST_CASE("show_plr_recovery_prompt: null api is a safe no-op", "[plr][prompt]") {
    // The controller calls show_plr_recovery_prompt(get_moonraker_api(), plan),
    // and the api can be null in a headless context. The null-guard must return
    // before any LVGL / PrinterState access, so this must not crash.
    helix::PlrRecoveryPlan plan = helix::plr_build_plan(helix::PlrBackendType::SNAPMAKER, "a.gcode",
                                                        helix::PlrDetectResult{});
    REQUIRE_NOTHROW(show_plr_recovery_prompt(nullptr, plan));
}

TEST_CASE("plr_prompt_strings: an approximate-layer plan gets the caveated copy", "[plr][prompt]") {
    // A restore that re-homes without re-probing Z lands the layer a millimeter or two off, so
    // it must not get the wording that promises an exact resume.
    const helix::ui::PlrPromptStrings approximate{"approx {}", "approx generic"};
    const helix::ui::PlrPromptStrings standard{"standard {}", "standard generic"};
    const auto probed = helix::plr_build_plan(helix::PlrBackendType::CREALITY, "a.gcode", {});
    const auto snapshot = helix::plr_build_plan(helix::PlrBackendType::SNAPMAKER, "a.gcode", {});

    const auto caveated = helix::ui::plr_prompt_strings(probed, approximate, standard);
    CHECK(std::string(caveated.with_file) == "approx {}");
    CHECK(std::string(caveated.generic) == "approx generic");
    const auto exact = helix::ui::plr_prompt_strings(snapshot, approximate, standard);
    CHECK(std::string(exact.with_file) == "standard {}");
    CHECK(std::string(exact.generic) == "standard generic");
}
