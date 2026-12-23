// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "plugin_xml_policy.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::plugin::check_plugin_attr;
using helix::plugin::check_plugin_xml;

namespace {

std::string view_with(const std::string& body) {
    return "<component><view extends=\"lv_obj\">" + body + "</view></component>";
}

const std::string kButtonRowNames =
    R"( primary_name="ab__ok" secondary_name="ab__no" tertiary_name="ab__t"
        quaternary_name="ab__q" tertiary_divider_name="ab__dt" quaternary_divider_name="ab__dq")";

std::string button_row(const std::string& attrs) {
    return "<modal_button_row " + attrs + kButtonRowNames + "/>";
}

std::string button_row_with_btn_ok() {
    std::string row = button_row("");
    row.replace(row.find("ab__ok"), 6, "btn_ok");
    return row;
}

struct Row {
    const char* id;
    std::string xml; ///< a view body, or a whole <component>
    /// nullptr: accepted. Otherwise refused, with this in the message.
    const char* why = nullptr;
    const char* own = nullptr; ///< a component this plugin is registering
};

constexpr const char* kRefused = "";

} // namespace

TEST_CASE("plugin XML names only what the plugin owns or the app allows", "[plugin][xml_policy]") {
    const Row rows[] = {
        // Its own subjects and plugin_event.
        {"ab", R"(<lv_label bind_text="ab__status"/>
            <lv_button><event_cb trigger="clicked" callback="plugin_event" user_data="ab__go:3"/>
            </lv_button>
            <lv_obj><bind_flag_if_eq subject="ab__busy" flag="hidden" ref_value="0"/></lv_obj>)"},
        {"ab", R"(<color_dot color_hex_subject="ab__tag_hex"/>)"},
        {"ab", R"(<color_dot color_hex_subject="printer_hex"/>)", kRefused},
        {"ab", R"(<color_dot color_hex_subject="$hex"/>)", kRefused},

        // App callbacks and subjects.
        {"ab",
         R"(<lv_button><event_cb trigger="clicked" callback="on_estop_clicked"/></lv_button>)",
         kRefused},
        {"ab", R"(<text_input clear_callback="on_wifi_clear"/>)", kRefused},
        {"ab", R"(<lv_slider bind_value="extruder_target"/>)", kRefused},
        {"ab", R"(<lv_obj><bind_flag_if_eq subject="printer_connected" flag="hidden"
            ref_value="0"/></lv_obj>)",
         kRefused},
        {"ab", R"(<lv_button><event_cb trigger="clicked" callback="plugin_event"
            user_data="other__go"/></lv_button>)",
         kRefused},
        // Ownership would reject "$status" too; the message pins the prop rule itself.
        {"ab", R"(<lv_label bind_text="$status"/>)", "through a prop"},
        {"ab",
         "<component><subjects><int name=\"x\" value=\"0\"/></subjects>"
         "<view extends=\"lv_obj\"/></component>",
         kRefused},
        {"ab", "<component> not xml <", kRefused},

        // Both spellings of an lv_obj child.
        {"ab",
         R"(<lv_obj-event_cb trigger="clicked" callback="plugin_event" user_data="ab__go"/>)"},
        {"ab",
         R"(<lv_obj-event_cb trigger="clicked" callback="plugin_event" user_data="other__go"/>)",
         kRefused},
        {"ab", R"(<screen_load_event/>)", kRefused},
        {"ab", R"(<lv_obj-screen_load_event/>)", kRefused},
        {"ab", R"(<lv_obj-screen_create_event/>)", kRefused},

        // Components: app ones declare subject and callback props under free names, so
        // any off the allowlist could smuggle one past an attribute rule.
        {"ab", R"(<setting_toggle_row subject="printer_connected"/>)", kRefused},
        {"ab", "<component><view extends=\"temp_display\"/></component>", kRefused},
        {"ab", "<component><view extends=\"overlay_panel\"/></component>"},
        {"ab", R"(<overlay_panel title="Demo"/>)"},
        {"ab", "<component><view extends=\"ab__tile\"/></component>", nullptr, "ab__tile"},
        {"ab", R"(<ab__tile/>)", nullptr, "ab__tile"},
        {"ab", "<component><view extends=\"ab__panel\"/></component>", kRefused, "ab__tile"},
        {"ab", R"(<ab__row file_name="Benchy" job_user_data="x"/>)", nullptr, "ab__row"},
        {"demo", R"(<icon name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", R"(<ui_card name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", R"(<text_heading name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", R"(<text_body name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", R"(<text_muted name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", R"(<text_small name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", R"(<text_xs name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", R"(<text_tiny name="demo__x"/>)", nullptr, "demo__w"},
        {"demo", "<text_button/>", kRefused, "demo__w"},
        {"demo", "<icon name=\"other__x\"/>", kRefused, "demo__w"},
        {"demo", "<text_body bind_text=\"extruder_temp\"/>", kRefused, "demo__w"},
        {"demo", "<icon><event_cb trigger=\"clicked\" callback=\"settings_open\"/></icon>",
         kRefused, "demo__w"},
        // An id that prefixes an app name owns nothing of it.
        {"ams", R"(<ams_device_operations/>)", kRefused},
        {"ams", "<component><view extends=\"ams_device_operations\"/></component>", kRefused},
        {"extruder", R"(<lv_slider bind_value="extruder_target"/>)", kRefused},
        {"settings", R"(<lv_switch bind_checked="settings_animations_enabled"/>)", kRefused},

        // Object names: screen-wide lookups (modal_dialog, rename inputs) must never
        // resolve to a plugin object.
        {"ab", R"(<lv_obj name="modal_dialog"/>)", kRefused},
        {"ab", R"(<lv_textarea name="rename_input"/>)", kRefused},
        {"ab", R"(<lv_label name="ab__status"/>)"},
        {"ab", R"(<lv_label/>)"},
        // A prop or a style reference names no object.
        {"ab", "<component><api><prop name=\"title\" type=\"string\"/></api>"
               "<view extends=\"lv_obj\"/></component>"},
        {"ab", R"(<lv_obj-style name="card"/>)"},
        {"ab", R"(<bind_style name="card" subject="ab__on" ref_value="1"/>)"},
        {"ab", R"(<lv_obj-bind_style_if_eq name="card" subject="ab__on" ref_value="1"/>)"},
        {"p", R"(<plugin_canvas name="p__c"/>)"},
        {"p", R"(<plugin_canvas name="c"/>)", "object names must be p__<name>"},
        {"ab", R"(<plugin_table name="ab__tasks" flex_grow="1"/>)"},
        {"ab", R"(<plugin_table name="tasks"/>)", kRefused},

        // Fonts are base tokens; values outside #font_ are the XML engine's business.
        {"p", R"(<lv_label text="v" style_text_font="#font_body"/>)"},
        {"p", R"(<lv_label text="v" style_text_font="#font_small"/>)"},
        {"p", R"(<lv_label text="v" style_text_font="#font_heading_large"/>)", "base font tokens"},
        {"p", R"(<lv_label text="v" style_text_font="inches"/>)"},

        // cond expressions.
        {"ab", R"(<bind_flag_if cond="printer_connected == 1" flag="hidden"/>)", kRefused},
        {"ab", R"(<ui_button label_hidden_cond="not printer_connected"/>)", kRefused},
        {"ab", R"(<bind_flag_if cond="ab__x == 1" flag="hidden"/>)"},
        {"ab", R"x(<bind_flag_if cond="ab__x or ab__y and not (1 + 2 >= 3)" flag="hidden"/>)x"},
        // '.' is not in the expression grammar, so an app member access fails closed.
        {"ab", R"(<bind_flag_if cond="ab.x == 1" flag="hidden"/>)", kRefused},
        {"ab", R"(<bind_flag_if cond="3" flag="hidden"/>)"},

        // Breakpoint subjects are readable in conditional binds only.
        {"ab", R"(<lv_obj><bind_flag_if_eq subject="ui_breakpoint" flag="hidden" ref_value="0"/>
            <bind_style_if_ge name="s" subject="ui_breakpoint" ref_value="2"/></lv_obj>)"},
        {"ab", R"(<lv_obj><bind_flag_if_eq subject="ui_breakpoint_v" flag="hidden" ref_value="0"/>
            <bind_style_if_ge name="s" subject="ui_breakpoint_v" ref_value="2"/></lv_obj>)"},
        {"ab", R"(<lv_obj><bind_flag_if_eq subject="ui_is_portrait" flag="hidden" ref_value="0"/>
            <bind_style_if_ge name="s" subject="ui_is_portrait" ref_value="2"/></lv_obj>)"},
        {"ab", R"(<lv_slider bind_value="ui_breakpoint"/>)", kRefused},
        {"ab", R"(<lv_label bind_text="ui_breakpoint"/>)", kRefused},
        {"ab", R"(<lv_obj><bind_flag_if subject="ab__x" cond="ui_breakpoint lt 2" flag="hidden"/>
            </lv_obj>)"},

        // Dialog chrome names objects through *_name props and takes only plugin_event.
        {"ab",
         R"(<ui_dialog><modal_header title="Pick" icon_name="ab__hi" title_name="ab__ht"
            close_name="ab__hc"/>)" +
             button_row(R"(primary_callback="plugin_event" primary_user_data="ab__accept:1")") +
             "</ui_dialog>"},
        {"ab", R"(<modal_button_row primary_callback="plugin_event"/>)", "primary_name"},
        {"ab", R"(<modal_header title="x"/>)", "icon_name"},
        {"ab", button_row_with_btn_ok(), "primary_name=\"btn_ok\""},
        {"ab", button_row(R"(primary_callback="on_save")"), kRefused},
        {"ab", button_row(R"(primary_callback="plugin_event" primary_user_data="other__go")"),
         kRefused},
        {"ab", button_row(R"(primary_callback="plugin_event" primary_user_data="ab__go:2")")},

        // Consts.
        {"ab", R"(<component><consts><px name="ab__w_small" value="4"/>
            <color name="ab__tint" value="0xff0000"/></consts><view extends="lv_obj"/></component>)"},
        {"ab", R"(<component><consts><px name="space_md" value="4"/></consts>
            <view extends="lv_obj"/></component>)",
         "space_md"},
        {"ab", R"(<px name="ab__w" value="4"/>)", kRefused},

        // Image icons.
        {"ab", R"(<icon src="ab__oil" size="lg"/>)"},
        {"ab", R"(<icon src="water"/>)"},
        {"ab", R"(<icon src="cd__oil"/>)", "an image icon must be named ab__<name>"},

        // A subject_*_event stores a raw subject pointer as event user_data and adds no
        // observer, so the writing object can outlive a subject freed at unload. A plugin
        // reaches the same effect safely through plugin_event plus s:set in Lua.
        {"ab", R"(<lv_obj-subject_set_int_event subject="ab__n" value="1"/>)", kRefused},
        {"ab", R"(<lv_obj-subject_set_float_event subject="ab__n" value="1"/>)", kRefused},
        {"ab", R"(<lv_obj-subject_set_string_event subject="ab__s" value="x"/>)", kRefused},
        {"ab", R"(<lv_obj-subject_increment_event subject="ab__n"/>)", kRefused},
        {"ab", R"(<lv_obj-subject_toggle_event subject="ab__flag"/>)", kRefused},
        {"ab", R"(<subject_toggle_event subject="ab__flag"/>)", kRefused},
    };
    for (const Row& row : rows) {
        CAPTURE(row.id, row.xml);
        const std::string xml = row.xml.rfind("<component", 0) == 0 ? row.xml : view_with(row.xml);
        std::vector<std::string> own;
        if (row.own)
            own.push_back(row.own);
        const std::string got = check_plugin_xml(row.id, own, xml);
        if (!row.why) {
            CHECK(got == std::string());
        } else {
            CHECK_FALSE(got.empty());
            CHECK(got.find(row.why) != std::string::npos);
        }
    }
}

TEST_CASE("check_plugin_attr is the one attribute rule", "[plugin][xml_policy]") {
    struct Attr {
        const char* name;
        const char* value;
        bool refused;
    };
    const Attr attrs[] = {
        {"callback", "on_estop_clicked", true},
        {"callback", "plugin_event", false},
        {"bind_value", "extruder_target", true},
        {"bind_value", "ab__target", false},
        {"user_data", "hello__go:1", true},
        {"user_data", "ab__go:1", false},
        {"label_hidden_cond", "printer_connected", true},
        {"hidden_cond", "ab__ready or 1", false},
        {"bind_text", "$title", true},
        {"name", "modal_dialog", true},
        {"name", "ab__root", false},
        // Attributes that carry none of these roles are not the policy's business.
        {"width", "200", false},
        {"title", "anything", false},
        {"file_name", "Benchy", false},
    };
    for (const Attr& a : attrs) {
        CAPTURE(a.name, a.value);
        CHECK(check_plugin_attr("ab", a.name, a.value).has_value() == a.refused);
    }
}

#endif // HELIX_HAS_PLUGINS
