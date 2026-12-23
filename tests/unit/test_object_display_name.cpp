// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Object names come from the slicer in any script, while the UI fonts carry
// only what the active language needs. A name the label's font cannot draw is
// shown as "Object <n>", numbered like the object's badge.

#include "ui_exclude_object_badges.h"
#include "ui_fonts.h"
#include "ui_text.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/zero_lane_numbering.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {

// The compiled UI font. CJK glyphs reach it only through the fallback the
// zh/ja languages attach, which a test never loads.
const lv_font_t* const kFont = &noto_sans_14;

constexpr const char* kCjk = "\xE7\xAB\x8B\xE6\x96\xB9\xE4\xBD\x93"; // 立方体
constexpr const char* kMixed = "Cube_\xE7\xAB\x8B\xE6\x96\xB9";      // Cube_立方
constexpr const char* kCyrillic = "\xD0\x9A\xD1\x83\xD0\xB1_1";      // Куб_1

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "object_display_name keeps a drawable name, else numbers it",
                 "[object_display_name]") {
    struct Row {
        const char* name;
        int index;
        const char* shown;
    };
    const Row rows[] = {
        {"Cube_id_1", 0, "Cube_id_1"}, {kCyrillic, 4, kCyrillic}, {kCjk, 0, "Object 1"},
        {kMixed, 2, "Object 3"},       {"", 1, "Object 2"},       {kCjk, -1, "Object"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.index);
        CHECK(object_display_name(row.name, row.index, kFont) == row.shown);
    }

    ScopedZeroLaneNumbering zero; // printed objects are counted, not numbered positions
    CHECK(object_display_name(kCjk, 0, kFont) == "Object 1");
}
