// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_semantic_font_binding.cpp
 * @brief A text_font bound from XML must be able to override a semantic text
 *        widget's own font.
 *
 * apply_semantic_font() writes each text_* widget's font as an LVGL LOCAL
 * style, which outranks every ADDED style — and the XML engine applies
 * bind_style / bind_style_if_* through lv_obj_add_style — so a style carrying
 * text_font bound onto a text_small / text_body / ... was silently ignored and
 * the label kept the semantic font (prestonbrown/helixscreen#1614).
 *
 * The semantic font must instead ride a shared ADDED style created before the
 * nested bind elements are parsed, so addition order puts a bound font above
 * it. The inline style_text_font attribute stays a local style and keeps
 * outranking both (declarative rule 6).
 *
 * Run with: ./build/bin/helix-tests "[1614]"
 */

#include "../test_fixtures.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

namespace {

constexpr const char* kModeSubject = "semantic_font_test_mode";

/// One text_small with a compact-font bind, one without, one with an inline
/// font attribute — the three ways a text_* widget's font can be decided.
constexpr const char* kFixtureXml = R"(<component>
  <styles>
    <style name="compact_text" text_font="#font_xs"/>
  </styles>
  <view name="root" extends="lv_obj">
    <text_small name="bound_label">
      <bind_style_if_eq name="compact_text" subject="semantic_font_test_mode" ref_value="1"/>
    </text_small>
    <text_small name="plain_label"/>
    <text_small name="inline_label" style_text_font="#font_xs"/>
  </view>
</component>)";

/// The bind's subject. Registered into the global XML scope once; the value is
/// per-test state, so every test sets it before creating the component.
lv_subject_t* mode_subject() {
    return helix::test::xml_stand_in(kModeSubject, 0);
}

/// Register the fixture component (idempotent across test cases) and create it.
lv_obj_t* create_fixture(lv_obj_t* parent) {
    static bool registered = false;
    if (!registered) {
        REQUIRE(lv_xml_register_component_from_data("semantic_font_fixture", kFixtureXml) ==
                LV_RESULT_OK);
        registered = true;
    }
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "semantic_font_fixture", nullptr));
}

const lv_font_t* resolved_font(const char* token) {
    const lv_font_t* font = theme_manager_get_font(token);
    REQUIRE(font != nullptr);
    return font;
}

} // namespace

TEST_CASE("A label takes the semantic, bound or inline font, in rising order", "[xml][1614]") {
    XMLTestFixture fixture;
    lv_subject_t* mode = mode_subject();

    const lv_font_t* small = resolved_font("font_small");
    const lv_font_t* xs = resolved_font("font_xs");
    // The two tiers must be different faces for the checks to tell them apart.
    REQUIRE(small != xs);

    lv_obj_t* root = create_fixture(fixture.test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* bound = lv_obj_find_by_name(root, "bound_label");
    lv_obj_t* plain = lv_obj_find_by_name(root, "plain_label");
    lv_obj_t* inline_lbl = lv_obj_find_by_name(root, "inline_label");
    REQUIRE(bound != nullptr);
    REQUIRE(plain != nullptr);
    REQUIRE(inline_lbl != nullptr);

    // Selecting, de-selecting and selecting again: the inline attribute holds throughout.
    for (const int value : {1, 0, 1}) {
        CAPTURE(value);
        lv_subject_set_int(mode, value);
        CHECK(lv_obj_get_style_text_font(bound, LV_PART_MAIN) == (value ? xs : small));
        CHECK(lv_obj_get_style_text_font(plain, LV_PART_MAIN) == small);
        CHECK(lv_obj_get_style_text_font(inline_lbl, LV_PART_MAIN) == xs);
    }
}
