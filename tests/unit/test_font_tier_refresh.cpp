// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A runtime breakpoint change moves the type and the preset sizes, not just the boxes (#1210),
// registering the larger faces startup skipped.

#include "ui_breakpoint.h"
#include "ui_button.h"
#include "ui_icon.h"
#include "ui_switch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "asset_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

#include "../catch_amalgamated.hpp"

// Same shape again — the <icon> widget memoizes icon_font_* per size

// Notes section of #1210 — ui_switch_init_size_presets() had the same shape

// scripts/translations/registered_text_fonts.txt lists the text face names each
// breakpoint registers. A scaled-up font token resolves only to a registered
// name, so the CJK filename bake and prune read it to size their bins.
// HELIX_UPDATE_GOLDEN=1 rewrites it.
TEST_CASE_METHOD(XMLTestFixture,
                 "Each breakpoint registers the text faces the registered-fonts file lists",
                 "[font_tier][cjk_filename]") {
    std::string expected;
    for (int tier = 0; tier <= 6; ++tier) {
        expected += std::to_string(tier) + ":";
        for (const auto& name : AssetManager::text_font_names_for_breakpoint(tier))
            expected += " " + name;
        expected += "\n";
    }
    const std::string path = "scripts/translations/registered_text_fonts.txt";
    if (std::getenv("HELIX_UPDATE_GOLDEN")) {
        std::ofstream(path) << expected;
        WARN("rewrote " << path);
    } else {
        std::ifstream in(path);
        REQUIRE(in.good());
        const std::string actual((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
        CHECK(actual == expected);
    }
}
