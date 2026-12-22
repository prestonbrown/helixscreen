// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "xml_attribute_validator.h"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace xml_validator;

// Real parser content from LVGL for realistic testing

// Excerpt from lib/lvgl/src/xml/parsers/lv_xml_label_parser.c
static const char* kLabelParserContent = R"(
void lv_xml_label_apply(lv_xml_parser_state_t * state, const char ** attrs)
{
    void * item = lv_xml_state_get_item(state);

    lv_xml_obj_apply(state, attrs); /*Apply the common properties, e.g. width, height, styles flags etc*/

    for(int i = 0; attrs[i]; i += 2) {
        const char * name = attrs[i];
        const char * value = attrs[i + 1];

        if(lv_streq("text", name)) lv_label_set_text(item, value);
        else if(lv_streq("long_mode", name)) lv_label_set_long_mode(item, long_mode_text_to_enum_value(value));
#if LV_USE_TRANSLATION
        else if(lv_streq("translation_tag", name)) lv_label_set_translation_tag(item, value);
#endif
        else if(lv_streq("bind_text", name)) {
            lv_subject_t * subject = lv_xml_get_subject(&state->scope, value);
            if(subject == NULL) {
                LV_LOG_WARN("Subject \"%s\" doesn't exist in label bind_text", value);
                continue;
            }
            const char * fmt = lv_xml_get_value_of(attrs, "bind_text-fmt");
            if(fmt) {
                fmt = lv_strdup(fmt);
                lv_obj_add_event_cb(item, lv_event_free_user_data_cb, LV_EVENT_DELETE, (void *) fmt);
            }
            lv_label_bind_text(item, subject, fmt);
        }
    }
}
)";

// Excerpt from lib/lvgl/src/xml/parsers/lv_xml_obj_parser.c - lv_xml_obj_apply function
static const char* kObjParserContent = R"(
#define SET_STYLE_IF(prop, value) if(lv_streq(prop_name, "style_" #prop)) lv_obj_set_style_##prop(obj, value, selector)

void lv_xml_obj_apply(lv_xml_parser_state_t * state, const char ** attrs)
{
    void * item = lv_xml_state_get_item(state);

    for(int i = 0; attrs[i]; i += 2) {
        const char * name = attrs[i];
        const char * value = attrs[i + 1];
        size_t name_len = lv_strlen(name);

#if LV_USE_OBJ_NAME
        if(lv_streq("name", name)) {
            lv_obj_set_name(item, value);
        }
#endif
        if(lv_streq("x", name)) lv_obj_set_x(item, lv_xml_to_size(value));
        else if(lv_streq("y", name)) lv_obj_set_y(item, lv_xml_to_size(value));
        else if(lv_streq("width", name)) lv_obj_set_width(item, lv_xml_to_size(value));
        else if(lv_streq("height", name)) lv_obj_set_height(item, lv_xml_to_size(value));
        else if(lv_streq("align", name)) lv_obj_set_align(item, lv_xml_align_to_enum(value));
        else if(lv_streq("flex_flow", name)) lv_obj_set_flex_flow(item, lv_xml_flex_flow_to_enum(value));
        else if(lv_streq("flex_grow", name)) lv_obj_set_flex_grow(item, lv_xml_atoi(value));
        else if(lv_streq("hidden", name)) lv_obj_set_flag(item, LV_OBJ_FLAG_HIDDEN, lv_xml_to_bool(value));
        else if(lv_streq("clickable", name)) lv_obj_set_flag(item, LV_OBJ_FLAG_CLICKABLE, lv_xml_to_bool(value));
        else if(lv_streq("scrollable", name)) lv_obj_set_flag(item, LV_OBJ_FLAG_SCROLLABLE, lv_xml_to_bool(value));
        else if(lv_streq("bind_checked", name)) {
            lv_subject_t * subject = lv_xml_get_subject(&state->scope, value);
            if(subject) {
                lv_obj_bind_checked(item, subject);
            }
        }

        else if(name_len > 6 && lv_memcmp("style_", name, 6) == 0) {
            apply_styles(state, item, name, value);
        }
    }
}

static void apply_styles(lv_xml_parser_state_t * state, lv_obj_t * obj, const char * name, const char * value)
{
    char name_local[512];
    lv_strlcpy(name_local, name, sizeof(name_local));

    lv_style_selector_t selector;
    const char * prop_name = lv_xml_style_string_process(name_local, &selector);

    SET_STYLE_IF(width, lv_xml_to_size(value));
    else SET_STYLE_IF(min_width, lv_xml_to_size(value));
    else SET_STYLE_IF(max_width, lv_xml_to_size(value));
    else SET_STYLE_IF(height, lv_xml_to_size(value));
    else SET_STYLE_IF(bg_color, lv_xml_to_color(value));
    else SET_STYLE_IF(bg_opa, lv_xml_to_opa(value));
    else SET_STYLE_IF(pad_all, lv_xml_atoi(value));
    else SET_STYLE_IF(pad_left, lv_xml_atoi(value));
    else SET_STYLE_IF(pad_right, lv_xml_atoi(value));
    else SET_STYLE_IF(pad_top, lv_xml_atoi(value));
    else SET_STYLE_IF(pad_bottom, lv_xml_atoi(value));
    else SET_STYLE_IF(text_color, lv_xml_to_color(value));
    else SET_STYLE_IF(text_font, lv_xml_get_font(&state->scope, value));
    else SET_STYLE_IF(radius, lv_xml_to_size(value));
    else SET_STYLE_IF(flex_flow, lv_xml_flex_flow_to_enum(value));
    else SET_STYLE_IF(flex_grow, lv_xml_atoi(value));
}
)";

// Widget registration from lib/lvgl/src/xml/lv_xml.c
static const char* kWidgetRegistrationContent = R"(
void lv_xml_init(void)
{
    lv_xml_register_widget("lv_obj", lv_xml_obj_create, lv_xml_obj_apply);

#if LV_USE_BUTTON
    lv_xml_register_widget("lv_button", lv_xml_button_create, lv_xml_button_apply);
#endif

#if LV_USE_LABEL
    lv_xml_register_widget("lv_label", lv_xml_label_create, lv_xml_label_apply);
#endif

#if LV_USE_IMAGE
    lv_xml_register_widget("lv_image", lv_xml_image_create, lv_xml_image_apply);
#endif

    lv_xml_register_widget("lv_obj-event_cb", lv_obj_xml_event_cb_create, lv_obj_xml_event_cb_apply);
    lv_xml_register_widget("lv_obj-bind_flag_if_eq", lv_obj_xml_bind_flag_create, lv_obj_xml_bind_flag_apply);
}
)";

// Custom widget registration from project source
static const char* kCustomWidgetRegistrationContent = R"(
void ui_button_init() {
    lv_xml_register_widget("ui_button", ui_button_create, ui_button_apply);
    spdlog::debug("[ui_button] Registered semantic button widget");
}

void helix::ui::icon::register_widget() {
    lv_xml_register_widget("icon", ui_icon_xml_create, ui_icon_xml_apply);
    spdlog::trace("[Icon] Font-based icon widget registered with XML system");
}
)";

// Real icon.xml component from ui_xml/icon.xml
static const char* kIconComponentXml = R"(<?xml version="1.0"?>
<component>
  <api>
    <prop name="src" type="string" default="home"/>
    <prop name="size" type="string" default="xl"/>
    <prop name="variant" type="string" default=""/>
    <prop name="color" type="string" default=""/>
  </api>
  <consts>
    <px name="size_xs" value="16"/>
    <px name="size_sm" value="24"/>
  </consts>
  <view extends="lv_label"/>
</component>
)";

// Component without explicit extends
static const char* kSimpleComponentXml = R"(<?xml version="1.0"?>
<component>
  <api>
    <prop name="title" type="string" default=""/>
  </api>
  <view>
    <lv_obj width="100%" height="auto"/>
  </view>
</component>
)";

// Non-component XML (just a view)
static const char* kNonComponentXml = R"(<?xml version="1.0"?>
<view>
  <lv_obj name="root" width="100%" height="100%">
    <lv_label text="Hello"/>
  </lv_obj>
</view>
)";

// Event callback pseudo-widget parser content
static const char* kEventCbParserContent = R"(
void lv_obj_xml_event_cb_apply(lv_xml_parser_state_t * state, const char ** attrs)
{
    const char * trigger_str = lv_xml_get_value_of(attrs, "trigger");
    lv_event_code_t code = LV_EVENT_CLICKED;
    if(trigger_str) code = lv_xml_trigger_text_to_enum_value(trigger_str);

    const char * cb_str = lv_xml_get_value_of(attrs, "callback");
    if(cb_str == NULL) {
        LV_LOG_WARN("callback is mandatory for event-call_function");
        return;
    }

    lv_obj_t * obj = lv_xml_state_get_parent(state);
    lv_event_cb_t cb = lv_xml_get_event_cb(&state->scope, cb_str);

    const char * user_data_str = lv_xml_get_value_of(attrs, "user_data");
    char * user_data = NULL;
    if(user_data_str) user_data = lv_strdup(user_data_str);

    lv_obj_add_event_cb(obj, cb, code, user_data);
}
)";

using Set = std::unordered_set<std::string>;

TEST_CASE("extract_attributes_from_parser finds every attribute a parser reads",
          "[xml-validator]") {
    struct Row {
        const char* name;
        const char* content;
        Set attrs;
    };
    const Row rows[] = {
        {"label",
         kLabelParserContent,
         {"text", "long_mode", "bind_text", "bind_text-fmt", "translation_tag"}},
        {"obj, with its SET_STYLE_IF styles",
         kObjParserContent,
         {"name",
          "x",
          "y",
          "width",
          "height",
          "align",
          "flex_flow",
          "flex_grow",
          "hidden",
          "clickable",
          "scrollable",
          "bind_checked",
          "style_width",
          "style_min_width",
          "style_max_width",
          "style_height",
          "style_bg_color",
          "style_bg_opa",
          "style_pad_all",
          "style_pad_left",
          "style_pad_right",
          "style_pad_top",
          "style_pad_bottom",
          "style_text_color",
          "style_text_font",
          "style_radius",
          "style_flex_flow",
          "style_flex_grow"}},
        {"event_cb", kEventCbParserContent, {"trigger", "callback", "user_data"}},
        {"empty", "", {}},
        {"no lv_streq", "int main() { return 0; }", {}},
        {"unterminated string", R"(lv_streq("broken, name))", {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        Set attrs = extract_attributes_from_parser(row.content, "widget");
        attrs.erase("style_prop"); // the macro's own definition in the obj excerpt
        CHECK(attrs == row.attrs);
    }
}

TEST_CASE("extract_widget_registration pairs each widget with its apply function",
          "[xml-validator]") {
    using Regs = std::vector<std::pair<std::string, std::string>>;
    struct Row {
        const char* name;
        const char* content;
        Regs registrations;
    };
    const Row rows[] = {
        {"engine widgets",
         kWidgetRegistrationContent,
         {{"lv_obj", "lv_xml_obj_apply"},
          {"lv_button", "lv_xml_button_apply"},
          {"lv_label", "lv_xml_label_apply"},
          {"lv_image", "lv_xml_image_apply"},
          {"lv_obj-event_cb", "lv_obj_xml_event_cb_apply"},
          {"lv_obj-bind_flag_if_eq", "lv_obj_xml_bind_flag_apply"}}},
        {"project widgets",
         kCustomWidgetRegistrationContent,
         {{"ui_button", "ui_button_apply"}, {"icon", "ui_icon_xml_apply"}}},
        {"empty", "", {}},
        {"no registrations", "int main() { return 0; }", {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(extract_widget_registration(row.content) == row.registrations);
    }
}

TEST_CASE("extract_component_props reads the base and props, ignoring comments",
          "[xml-validator]") {
    struct Row {
        const char* name;
        const char* xml;
        const char* extends;
        Set props;
    };
    const Row rows[] = {
        {"icon", kIconComponentXml, "lv_label", {"src", "size", "variant", "color"}},
        {"view without extends", kSimpleComponentXml, "lv_obj", {"title"}},
        {"not a component", kNonComponentXml, "", {}},
        {"empty", "", "", {}},
        {"malformed", "<component><api><prop name=", "", {}},
        {"view in a comment",
         R"(<component><!-- Usage: <view extends="my_panel" title="X"/> -->
            <view extends="lv_obj"/></component>)",
         "lv_obj",
         {}},
        {"prop in a comment",
         R"(<component><api><!-- <prop name="retired" type="string"/> -->
            <prop name="live" type="string"/></api><view extends="lv_obj"/></component>)",
         "lv_obj",
         {"live"}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto info = extract_component_props(row.xml);
        CHECK(info.extends == row.extends);
        CHECK(info.props == row.props);
    }
}

TEST_CASE("build_inheritance_tree adds each ancestor's attributes, and survives a bad chain",
          "[xml-validator]") {
    CHECK(build_inheritance_tree(WidgetDatabase{}).empty());

    WidgetDatabase db;
    db.widget_attrs = {{"lv_obj", {"x", "width"}},
                       {"lv_label", {"text"}},
                       {"icon", {"src"}},
                       {"orphan", {"custom"}},
                       {"a", {"ca"}},
                       {"b", {"cb"}},
                       {"self", {"cs"}}};
    db.inheritance = {{"lv_obj", ""},       {"lv_label", "lv_obj"},
                      {"icon", "lv_label"}, {"orphan", "no_such_parent"},
                      {"a", "b"},           {"b", "a"},
                      {"self", "self"}};

    const std::unordered_map<std::string, Set> expected = {{"lv_obj", {"x", "width"}},
                                                           {"lv_label", {"x", "width", "text"}},
                                                           {"icon", {"x", "width", "text", "src"}},
                                                           {"orphan", {"custom"}},
                                                           {"a", {"ca", "cb"}},
                                                           {"b", {"ca", "cb"}},
                                                           {"self", {"cs"}}};
    CHECK(build_inheritance_tree(db) == expected);
}
