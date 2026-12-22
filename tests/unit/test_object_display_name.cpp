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

TEST_CASE("font_renders_text needs every glyph, in the font or its fallbacks",
          "[object_display_name][ui_text]") {
    // A copy whose own glyph table has nothing.
    lv_font_t empty = noto_sans_14;
    empty.get_glyph_dsc = [](const lv_font_t*, lv_font_glyph_dsc_t*, uint32_t, uint32_t) {
        return false;
    };
    empty.fallback = nullptr;
    lv_font_t backed = empty;
    backed.fallback = kFont;

    struct Row {
        const char* name;
        const lv_font_t* font;
        const char* text;
        bool renders;
    };
    const Row rows[] = {
        {"ascii", kFont, "Cube_id_1 copy (2)", true},
        {"cyrillic", kFont, kCyrillic, true},
        {"empty", kFont, "", true},
        {"controls", kFont, "two\nlines\t", true},
        {"no font", nullptr, kCjk, true},
        {"CJK", kFont, kCjk, false},
        {"partly CJK", kFont, kMixed, false},
        {"lead byte, no continuation", kFont,
         "Pi\xE8"
         "ce",
         false},
        {"lone continuation byte", kFont, "Part\x80", false},
        {"no glyphs, no fallback", &empty, "A", false},
        {"glyph from the fallback", &backed, "A", true},
        {"missing from the fallback too", &backed, kCjk, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(font_renders_text(row.font, row.text) == row.renders);
    }
}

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

TEST_CASE_METHOD(LVGLTestFixture, "object_display_name numbers by position in the defined list",
                 "[object_display_name]") {
    const std::vector<std::string> defined = {"Cube_id_0", kCjk, kMixed};
    CHECK(object_display_name(defined, "Cube_id_0", kFont) == "Cube_id_0");
    CHECK(object_display_name(defined, kCjk, kFont) == "Object 2");
    CHECK(object_display_name(defined, kMixed, kFont) == "Object 3");
    // Klipper upper-cases names; a viewer-cased one still finds its place.
    CHECK(object_display_name({"CONE_ID_0", "CUBE_\xE7\xAB\x8B\xE6\x96\xB9"}, kMixed, kFont) ==
          "Object 2");
    CHECK(object_display_name(defined, "\xE6\x9C\xAA\xE7\x9F\xA5", kFont) == "Object"); // 未知
}

TEST_CASE("defined_object_index matches names case-insensitively, as Klipper stores them",
          "[object_display_name][pre_start_exclude]") {
    const std::vector<std::string> defined = {"CONE_ID_0", "CUBE_\xE7\xAB\x8B\xE6\x96\xB9"};
    CHECK(defined_object_index(defined, "CONE_ID_0") == 0);
    CHECK(defined_object_index(defined, "Cone_id_0") == 0);
    CHECK(defined_object_index(defined, kMixed) == 1);
    CHECK(defined_object_index(defined, "Cylinder") == -1);
    CHECK(defined_object_index({}, "Cone_id_0") == -1);
}
