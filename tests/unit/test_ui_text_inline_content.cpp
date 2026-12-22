// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: drives a HelixScreen typography widget through ui_xml at runtime
//
// Inline element text through a HelixScreen SEMANTIC TYPOGRAPHY widget.
//
// The engine-level inline-text behavior -- PCDATA accumulation, HTML-style
// whitespace collapse, entity decoding, $prop/#const substitution, attribute
// precedence, mixed content, the root-<view> drop -- lives in the standalone
// helix-xml suite, in lib/helix-xml/tests/cases/test_inline_text.c. It drives
// lv_label there, because helix-xml has no idea `text_muted` exists.
//
// The half that is HelixScreen's own contract stays here: `text_muted`
// (and its siblings text_heading / text_body / text_small / text_xs) is a widget
// registered by src/ui/components/ui_text.cpp with its own apply callback, ui_text_apply().
// The engine synthesizes {text, translation_tag} from the inline content and
// hands that pair to whatever apply_cb the element's processor registered -- so
// if ui_text_apply() ever stopped delegating to lv_xml_label_apply() (say, a
// refactor that only kept the stroke_* / text_transform handling), every
// `<text_muted>Some string</text_muted>` in ui_xml/ would silently render blank
// and nothing in the engine suite would notice.
//
// The first case pins both halves of that forwarding contract:
//   - text=            : the literal reaches lv_label_set_text()
//   - translation_tag= : the SYNTHESIZED TAG is stored on the label, not merely
//                        applied as a literal. With no pack registered lv_tr()
//                        falls back to the tag string itself, so the two are
//                        indistinguishable by reading the text -- proving it
//                        takes a real pack and a language switch under a built
//                        tree.

#include "../test_fixtures.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

namespace {

// Registers a one-off component from an XML string and instantiates it.
// Returns the named child, or nullptr.
lv_obj_t* create_and_find(XMLTestFixture& fx, const char* comp_name, const char* xml,
                          const char* child_name) {
    if (lv_xml_register_component_from_data(comp_name, xml) != LV_RESULT_OK)
        return nullptr;
    lv_obj_t* root = fx.create_component(comp_name);
    if (!root)
        return nullptr;
    return lv_obj_find_by_name(root, child_name);
}

// Registers a pack holding one English key and its German text, and selects "en". The
// pack stays registered for the life of the binary: LVGL cannot remove one pack.
void add_probe_pack(const char* key, const char* german) {
    lv_translation_pack_t* pack = lv_translation_add_dynamic();
    REQUIRE(pack != nullptr);
    lv_translation_add_language(pack, "en");
    lv_translation_add_language(pack, "de");
    lv_translation_tag_dsc_t* tag = lv_translation_add_tag(pack, key);
    REQUIRE(tag != nullptr);
    lv_translation_set_tag_translation(pack, tag, 0, key);
    lv_translation_set_tag_translation(pack, tag, 1, german);
    lv_translation_set_language("en");
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "text_muted forwards the synthesized translation tag, not just the literal",
                 "[xml][inline_text][ui_text][translation]") {
    // The key is mangled nonsense, so the leftover pack shadows no catalog string.
    add_probe_pack("Zz inline i18n probe zZ", "Zz fake Deutsch probe zZ");

    const char* xml = R"(<component>
  <view extends="lv_obj" width="300" height="300">
    <text_muted name="msg">Zz inline i18n probe zZ</text_muted>
  </view>
</component>)";
    lv_obj_t* msg = create_and_find(*this, "it_semantic_i18n", xml, "msg");
    REQUIRE(msg != nullptr);
    CHECK(lv_streq(lv_label_get_text(msg), "Zz inline i18n probe zZ"));

    // If ui_text_apply() had dropped translation_tag= and only forwarded text=,
    // the label would keep the English literal across this switch.
    lv_translation_set_language("de");
    process_lvgl(50);
    CHECK(lv_streq(lv_label_get_text(msg), "Zz fake Deutsch probe zZ"));

    lv_translation_set_language("en");
}

// A literal text= with no translation_tag= is its own tag (the engine implies
// it), so it must reach ui_text_apply() and ui_button's apply the same way the
// inline form does.
TEST_CASE_METHOD(XMLTestFixture, "a literal text attribute with no tag is translated",
                 "[xml][ui_text][translation]") {
    add_probe_pack("Zz implied i18n probe zZ", "Zz implied Deutsch zZ");

    const char* xml = R"(<component>
  <view extends="lv_obj" width="300" height="300">
    <text_muted name="msg" text="Zz implied i18n probe zZ"/>
    <ui_button name="btn" text="Zz implied i18n probe zZ"/>
    <button_group_item name="item" text="Zz implied i18n probe zZ"/>
  </view>
</component>)";
    REQUIRE(lv_xml_register_component_from_data("it_implied_tag", xml) == LV_RESULT_OK);
    lv_obj_t* root = create_component("it_implied_tag");
    REQUIRE(root != nullptr);
    lv_obj_t* msg = lv_obj_find_by_name(root, "msg");
    lv_obj_t* btn = lv_obj_find_by_name(root, "btn");
    REQUIRE(msg != nullptr);
    REQUIRE(btn != nullptr);
    lv_obj_t* btn_label = lv_obj_get_child_by_type(btn, 0, &lv_label_class);
    REQUIRE(btn_label != nullptr);
    // A component that hands its text to a button passes the implied tag along.
    lv_obj_t* item = lv_obj_find_by_name(root, "item");
    REQUIRE(item != nullptr);
    lv_obj_t* item_label = lv_obj_get_child_by_type(item, 0, &lv_label_class);
    REQUIRE(item_label != nullptr);

    lv_translation_set_language("de");
    process_lvgl(50);
    CHECK(lv_streq(lv_label_get_text(msg), "Zz implied Deutsch zZ"));
    CHECK(lv_streq(lv_label_get_text(btn_label), "Zz implied Deutsch zZ"));
    CHECK(lv_streq(lv_label_get_text(item_label), "Zz implied Deutsch zZ"));

    lv_translation_set_language("en");
}

// helix::ui::is_translation_key() is the engine's key callback, so a literal it
// rejects keeps its text even when some pack happens to carry it as a key.
TEST_CASE_METHOD(XMLTestFixture, "a non-key literal implies no translation tag",
                 "[xml][ui_text][translation][implied_tags]") {
    add_probe_pack("-7.25", "Zz non-key leaked zZ");

    const char* xml = R"(<component>
  <view extends="lv_obj" width="300" height="300">
    <text_muted name="msg" text="-7.25"/>
  </view>
</component>)";
    REQUIRE(lv_xml_register_component_from_data("it_non_key_literal", xml) == LV_RESULT_OK);
    lv_obj_t* root = create_component("it_non_key_literal");
    REQUIRE(root != nullptr);
    lv_obj_t* msg = lv_obj_find_by_name(root, "msg");
    REQUIRE(msg != nullptr);

    lv_translation_set_language("de");
    process_lvgl(50);
    CHECK(lv_streq(lv_label_get_text(msg), "-7.25"));

    lv_translation_set_language("en");
}

// Modal::show and a theme switch run the palette walker over the tree, and the
// walker writes a local text color onto every label. An author's inline color
// is a local style too, so the walker must leave it alone (#1735).
TEST_CASE_METHOD(XMLTestFixture, "the palette walker keeps an inline style_text_color",
                 "[xml][ui_text][theme]") {
    const char* xml = R"(<component>
  <view extends="lv_obj" width="300" height="300">
    <text_small name="authored" text="Warn" style_text_color="#FF0000"/>
    <text_small name="themed" text="Plain"/>
  </view>
</component>)";
    REQUIRE(lv_xml_register_component_from_data("it_inline_color", xml) == LV_RESULT_OK);
    lv_obj_t* root = create_component("it_inline_color");
    REQUIRE(root != nullptr);
    lv_obj_t* authored = lv_obj_find_by_name(root, "authored");
    lv_obj_t* themed = lv_obj_find_by_name(root, "themed");
    REQUIRE(authored != nullptr);
    REQUIRE(themed != nullptr);

    lv_obj_set_style_text_color(themed, lv_color_hex(0x00FF00), LV_PART_MAIN);
    theme_apply_current_palette_to_tree(root);

    CHECK(lv_color_to_u32(lv_obj_get_style_text_color(authored, LV_PART_MAIN)) ==
          lv_color_to_u32(lv_color_hex(0xFF0000)));
    // The walker still themes a label nobody colored in XML.
    CHECK(lv_color_to_u32(lv_obj_get_style_text_color(themed, LV_PART_MAIN)) !=
          lv_color_to_u32(lv_color_hex(0x00FF00)));
}
