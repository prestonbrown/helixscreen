// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_settings.cpp
 * @brief Web Setup's settings API: the settings pages' XML read as the browser's
 * structure, every row on them decided (acted on or excluded), and the endpoint's
 * all-or-nothing apply and one-deep revert.
 */

#include "ui_panel_settings.h"
#include "ui_settings_print_cost.h"

#include "../lvgl_ui_test_fixture.h"
#include "display_settings_manager.h"
#include "settings_manager.h"
#include "web_setup_settings.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

// ---------------------------------------------------------------------------
// The real settings pages
// ---------------------------------------------------------------------------

TEST_CASE("web settings: every row on the Settings pages is acted on or excluded, and no "
          "entry names a row the pages lack",
          "[web_setup][web_settings]") {
    std::vector<std::string> other_controls;
    const std::vector<XmlSettingRow> rows = scan_settings_rows(read_ui_xml, &other_controls);
    REQUIRE(rows.size() > 30);
    // A control that is not a setting row cannot be offered, so it cannot be on a page.
    CHECK(other_controls.empty());
    for (const std::string& c : other_controls) {
        UNSCOPED_INFO(c);
    }

    std::set<std::string> names, pages;
    for (const XmlSettingRow& r : rows) {
        names.insert(r.row);
        pages.insert(r.page);
        const bool acted = std::any_of(setting_actions().begin(), setting_actions().end(),
                                       [&r](const SettingAction& a) { return r.row == a.row; });
        const bool excluded =
            std::any_of(excluded_rows().begin(), excluded_rows().end(),
                        [&r](const ExcludedRow& e) { return r.row == e.name || r.page == e.name; });
        INFO(r.page << "#" << r.row);
        CHECK(acted != excluded);
        CHECK_FALSE(r.label.empty());
        CHECK_FALSE(r.section.empty());
        CHECK_FALSE(r.group_title.empty());
    }
    for (const SettingAction& a : setting_actions()) {
        INFO(a.row);
        CHECK(names.count(a.row) == 1);
    }
    for (const ExcludedRow& e : excluded_rows()) {
        INFO(e.name);
        CHECK(std::string(e.reason).size() > 0);
        // A row or page scanned now, or a page kept off ahead of any path to it.
        const bool scanned = names.count(e.name) + pages.count(e.name) == 1;
        CHECK((scanned || (std::string(e.name).rfind("settings_", 0) == 0 &&
                           read_ui_xml(e.name).has_value())));
    }
}

TEST_CASE("web settings: every row the hub shows opens a known page", "[web_setup][web_settings]") {
    const auto hub = read_ui_xml("settings_panel");
    REQUIRE(hub.has_value());
    size_t at = 0;
    int seen = 0;
    while ((at = hub->find("<setting_action_row", at)) != std::string::npos) {
        const size_t n = hub->find("name=\"", at) + 6;
        const std::string name = hub->substr(n, hub->find('"', n) - n);
        INFO(name);
        const auto page = std::find_if(hub_pages().begin(), hub_pages().end(),
                                       [&name](const HubPage& p) { return name == p.hub_row; });
        REQUIRE(page != hub_pages().end());
        if (page->page[0] != '\0') {
            CHECK(read_ui_xml(page->page).has_value());
        }
        ++seen;
        at = n;
    }
    CHECK(seen == static_cast<int>(hub_pages().size()));
}

// ---------------------------------------------------------------------------
// The scanner on pages of its own
// ---------------------------------------------------------------------------

namespace {

const std::map<std::string, std::string> kFakeXml = {
    {"settings_panel", R"(<component><view>
  <setting_group name="group_screen">
    <setting_group_header title="SCREEN"/>
    <setting_action_row name="row_display" label="Display" callback="x"/>
  </setting_group>
  <setting_group name="group_helixscreen">
    <setting_group_header title="HELIXSCREEN"/>
    <setting_action_row name="row_system" label="System" callback="y">
      <bind_flag_if_eq subject="sys_ok" flag="hidden" ref_value="0"/>
    </setting_action_row>
    <setting_action_row name="row_plugins" label="Plugins" callback="z"/>
  </setting_group>
</view></component>)"},
    {"settings_display_overlay", R"(<component>
  <view name="settings_display_overlay" extends="overlay_panel" title="Display">
    <!-- <setting_toggle_row name="row_commented" label="Not a row"/> -->
    <setting_toggle_row name="row_t" label="Toggle It" description="On &amp; off" subject="t_subj"/>
    <setting_slider_row name="row_r" label="Range" min="10" max="50" value_format="%d%%"
                        value_subject="r_subj"/>
    <fake_choice_row/>
    <lv_obj name="box">
      <bind_flag_if cond="cap eq 0" flag="hidden" invert="true"/>
      <setting_toggle_row name="row_boxed" label="Boxed" subject="b_subj">
        <bind_flag_if_not_eq subject="kind" flag="hidden" ref_value="2"/>
      </setting_toggle_row>
    </lv_obj>
    <setting_toggle_row name="row_static" label="Static" subject="s_subj" hidden="true"/>
    <fake_group_rows/>
  </view>
</component>)"},
    {"fake_group_rows", R"(<component>
  <api><prop name="what" type="string" default="Nested"/></api>
  <view name="fake_group_rows" extends="lv_obj">
    <bind_flag_if_eq subject="grp" flag="hidden" ref_value="0"/>
    <setting_toggle_row name="row_nested" label="$what" subject="n_subj">
      <bind_flag_if_eq subject="mode_${what}" flag="hidden" ref_value="0" invert="1"/>
    </setting_toggle_row>
  </view>
</component>)"},
    {"fake_choice_row", R"(<component>
  <api><prop name="label" type="string" default="Picked"/></api>
  <view name="row_c" extends="setting_dropdown_row" label="$label"
        options="Never&#10;Soon&#10;Later" options_tag="Never&#10;Soon&#10;Later">
    <bind_flag_if_eq subject="has_c" flag="hidden" ref_value="0"/>
  </view>
</component>)"},
    {"settings_system_overlay", R"(<component>
  <view name="settings_system_overlay" title="System">
    <setting_dropdown_row name="row_o" label="Data" bind_options="o_list" bind_selected="o_subj"/>
  </view>
</component>)"},
};

std::optional<std::string> fake_read(const std::string& stem) {
    const auto it = kFakeXml.find(stem);
    return it == kFakeXml.end() ? std::nullopt : std::optional<std::string>(it->second);
}

const XmlSettingRow* row_named(const std::vector<XmlSettingRow>& rows, const std::string& name) {
    for (const auto& r : rows) {
        if (r.row == name) {
            return &r;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("web settings: a sub-page is scanned after its parent, hidden where its opener is",
          "[web_setup][web_settings]") {
    const std::map<std::string, std::string> xml = {
        {"settings_panel", R"(<component><view>
  <setting_group name="group_printer">
    <setting_group_header title="PRINTER"/>
    <setting_action_row name="row_printing" label="Printing" callback="x"/>
  </setting_group>
</view></component>)"},
        {"settings_printing_overlay", R"(<component>
  <view name="settings_printing_overlay" title="Printing">
    <setting_toggle_row name="row_p" label="P" subject="p_subj"/>
    <setting_action_row name="row_macro_buttons" label="Macro Buttons" callback="y">
      <bind_flag_if_eq subject="has_macros" flag="hidden" ref_value="0"/>
    </setting_action_row>
    <setting_action_row name="row_elsewhere" label="Elsewhere" callback="z"/>
  </view>
</component>)"},
        {"macro_buttons_overlay", R"(<component>
  <view name="macro_buttons_overlay" title="Macro Buttons">
    <setting_dropdown_row name="row_m" label="M" bind_options="m_list" bind_selected="m_subj"/>
  </view>
</component>)"},
    };
    const auto rows = scan_settings_rows([&xml](const std::string& stem) {
        const auto it = xml.find(stem);
        return it == xml.end() ? std::nullopt : std::optional<std::string>(it->second);
    });
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].row == "row_p");
    const XmlSettingRow& m = rows[1];
    CHECK(m.row == "row_m");
    CHECK(m.page == "macro_buttons_overlay");
    CHECK(m.section == "Macro Buttons");
    CHECK(m.group == "printer");
    CHECK(m.group_title == "PRINTER");
    CHECK(m.options_subject == "m_list");
    REQUIRE(m.hidden_when.size() == 1);
    CHECK(m.hidden_when[0] == "(has_macros eq 0)");
}

TEST_CASE("web settings: every sub-page is opened by a row on its parent hub page",
          "[web_setup][web_settings]") {
    REQUIRE_FALSE(sub_pages().empty());
    for (const SubPage& sub : sub_pages()) {
        INFO(sub.page);
        const bool parent_is_hub_page =
            std::any_of(hub_pages().begin(), hub_pages().end(), [&sub](const HubPage& p) {
                return std::string(sub.parent_page) == p.page;
            });
        CHECK(parent_is_hub_page);
        const auto parent = read_ui_xml(sub.parent_page);
        REQUIRE(parent.has_value());
        CHECK(parent->find("name=\"" + std::string(sub.action_row) + "\"") != std::string::npos);
        CHECK(read_ui_xml(sub.page).has_value());
    }
}

TEST_CASE("web settings: the scanner reads rows, components, groups and hide bindings from XML",
          "[web_setup][web_settings]") {
    const auto rows = scan_settings_rows(fake_read);
    std::vector<std::string> order;
    for (const auto& r : rows) {
        order.push_back(r.row);
    }
    CHECK(order == std::vector<std::string>{"row_t", "row_r", "row_c", "row_boxed", "row_static",
                                            "row_nested", "row_o"});

    const auto* t = row_named(rows, "row_t");
    REQUIRE(t != nullptr);
    CHECK(t->group == "screen");
    CHECK(t->group_title == "SCREEN");
    CHECK(t->section == "Display");
    CHECK(t->kind == SettingKind::Toggle);
    CHECK(t->description == "On & off");
    CHECK(t->subject == "t_subj");
    CHECK(t->hidden_when.empty());

    const auto* r = row_named(rows, "row_r");
    REQUIRE(r != nullptr);
    CHECK(r->kind == SettingKind::Range);
    CHECK(r->min == "10");
    CHECK(r->subject == "r_subj");

    const auto* c = row_named(rows, "row_c");
    REQUIRE(c != nullptr);
    CHECK(c->kind == SettingKind::Choice);
    CHECK(c->label == "Picked"); // the prop's default, through $label
    CHECK(c->options == "Never\nSoon\nLater");
    CHECK(c->hidden_when == std::vector<std::string>{"(has_c eq 0)"});

    const auto* boxed = row_named(rows, "row_boxed");
    REQUIRE(boxed != nullptr);
    CHECK(boxed->hidden_when == std::vector<std::string>{"(kind ne 2)", "not (cap eq 0)"});

    const auto* s = row_named(rows, "row_static");
    REQUIRE(s != nullptr);
    CHECK(s->hidden_when == std::vector<std::string>{"1"});

    // A row inside a component that is not itself a row: its props resolve, and the
    // component's own hide binding applies.
    const auto* nested = row_named(rows, "row_nested");
    REQUIRE(nested != nullptr);
    CHECK(nested->label == "Nested");
    CHECK(nested->section == "Display");
    CHECK(nested->hidden_when == std::vector<std::string>{"not (mode_Nested eq 0)", "(grp eq 0)"});

    // The hub row's own hide binding applies to every row on its page.
    const auto* o = row_named(rows, "row_o");
    REQUIRE(o != nullptr);
    CHECK(o->group == "helixscreen");
    CHECK(o->options_subject == "o_list");
    CHECK(o->hidden_when == std::vector<std::string>{"(sys_ok eq 0)"});
}

// ---------------------------------------------------------------------------
// The endpoint
// ---------------------------------------------------------------------------

namespace {

std::map<std::string, int> g_subjects;
std::vector<std::string> g_order;
int g_choice = 0;
/// row_o: a list published as data, and the entry chosen from it, by name.
std::string g_list;
std::string g_o;

std::vector<std::string> list_entries() {
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t nl; (nl = g_list.find('\n', start)) != std::string::npos; start = nl + 1) {
        out.push_back(g_list.substr(start, nl - start));
    }
    out.push_back(g_list.substr(start));
    return out;
}

const std::vector<SettingAction> kFakeActions = {
    {"row_t", "/t",
     [](int v) {
         g_subjects["t_subj"] = v;
         g_order.push_back("/t");
     },
     nullptr},
    {"row_r", "/r",
     [](int v) {
         g_subjects["r_subj"] = v;
         g_order.push_back("/r");
     },
     nullptr},
    {"row_c", "/c",
     [](int v) {
         g_choice = v;
         g_order.push_back("/c");
     },
     [] { return g_choice; }},
    {"row_boxed", "/b", [](int) {}, nullptr},
    {"row_static", "/s", [](int) {}, nullptr},
    {"row_nested", "/n", [](int) {}, nullptr},
    {"row_o", "/o",
     [](int i) {
         g_o = list_entries().at(static_cast<size_t>(i));
         g_order.push_back("/o");
     },
     [] {
         const auto e = list_entries();
         return static_cast<int>(std::find(e.begin(), e.end(), g_o) - e.begin());
     },
     // Saved by name, put back while the list still has it.
     [] {
         const std::string was = g_o;
         return Restore([was] {
             const auto e = list_entries();
             if (std::find(e.begin(), e.end(), was) == e.end()) {
                 return false;
             }
             g_o = was;
             return true;
         });
     }},
};
const std::vector<ExcludedRow> kFakeExcluded = {{"settings_system_overlay", "not offered"}};
const std::vector<ExcludedRow> kNoneExcluded = {};

struct FakeEndpoint {
    std::map<std::string, int> exprs;
    std::set<std::string> broken;
    int refreshes = 0;
    std::string printer = "p1";
    SettingsEndpoint endpoint;
    /// @param system_page Offers the System page's bound-list row (row_o) too.
    explicit FakeEndpoint(bool system_page = false) : endpoint(make_env(this, system_page)) {
        g_subjects = {{"t_subj", 0}, {"r_subj", 20}};
        g_order.clear();
        g_choice = 1;
        g_list = "a\nb\nc";
        g_o = "b";
    }
    static SettingsEndpoint::Env make_env(FakeEndpoint* self, bool system_page) {
        SettingsEndpoint::Env env;
        env.read_xml = fake_read;
        env.actions = &kFakeActions;
        env.excluded = system_page ? &kNoneExcluded : &kFakeExcluded;
        env.printer_id = [self] { return self->printer; };
        env.translate = [](const std::string& s) { return "tr:" + s; };
        // A condition a case sets has that value, one it marks broken cannot be
        // evaluated, and any other is false.
        env.evaluate = [self](const std::string& e) -> std::optional<int> {
            if (e == "1") {
                return 1;
            }
            if (self->broken.count(e)) {
                return std::nullopt;
            }
            const auto it = self->exprs.find(e);
            return it == self->exprs.end() ? 0 : it->second;
        };
        env.subject_int = [](const std::string& s) -> std::optional<int> {
            const auto it = g_subjects.find(s);
            return it == g_subjects.end() ? std::nullopt : std::optional<int>(it->second);
        };
        env.subject_string = [](const std::string& s) {
            return s == "o_list" ? std::optional<std::string>(g_list) : std::nullopt;
        };
        env.refresh = [self] { ++self->refreshes; };
        return env;
    }
    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        status = r.status;
        return r.body.empty() ? json() : json::parse(r.body, nullptr, false);
    }
    std::vector<std::string> keys() {
        int status = 0;
        const json j = call(SetupRoute::GetSettings, "", status);
        std::vector<std::string> out;
        for (const auto& g : j["groups"]) {
            for (const auto& s : g["sections"]) {
                for (const auto& v : s["settings"]) {
                    out.push_back(v["key"]);
                }
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE("web settings: GET offers what the page shows, translated, hidden rows left out",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    fx.exprs["(kind ne 2)"] = 1; // the boxed row is hidden on this screen
    fx.exprs["(grp eq 0)"] = 1;  // and so is the nested one
    int status = 0;
    json j = fx.call(SetupRoute::GetSettings, "", status);
    REQUIRE(status == 200);
    CHECK(fx.refreshes == 1); // lists that change while the app runs are published first
    CHECK(j["can_revert"] == false);
    REQUIRE(j["groups"].size() == 1); // the System page is excluded
    CHECK(j["groups"][0]["name"] == "tr:SCREEN");
    const json& section = j["groups"][0]["sections"][0];
    CHECK(section["name"] == "tr:Display");
    const json& settings = section["settings"];
    REQUIRE(settings.size() == 3); // row_boxed and the statically hidden row left out
    CHECK(settings[0] == json{{"key", "/t"},
                              {"label", "tr:Toggle It"},
                              {"description", "tr:On & off"},
                              {"kind", "toggle"},
                              {"value", false}});
    CHECK(settings[1]["min"] == 10);
    CHECK(settings[1]["max"] == 50);
    CHECK(settings[1]["unit"] == "%");
    CHECK(settings[1]["value"] == 20);
    CHECK(settings[2]["value"] == 1);
    CHECK(settings[2]["options"] == json::array({{{"value", 0}, {"label", "tr:Never"}},
                                                 {{"value", 1}, {"label", "tr:Soon"}},
                                                 {{"value", 2}, {"label", "tr:Later"}}}));

    fx.exprs["(kind ne 2)"] = 0;
    CHECK(fx.keys() == std::vector<std::string>{"/t", "/r", "/c", "/b"});
}

TEST_CASE("web settings: a valid POST runs every action in order and answers them read back",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    int status = 0;
    json j = fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":35,"/t":true,"/c":2}})", status);
    REQUIRE(status == 200);
    CHECK(g_order == std::vector<std::string>{"/r", "/t", "/c"});
    CHECK(j["values"] == json{{"/r", 35}, {"/t", true}, {"/c", 2}});
}

TEST_CASE("web settings: one bad value refuses the whole POST", "[web_setup][web_settings]") {
    FakeEndpoint fx;
    fx.exprs["(kind ne 2)"] = 1;
    json many = json::object();
    for (size_t i = 0; i <= kMaxSettingValues; ++i) {
        many["/k" + std::to_string(i)] = 1;
    }
    const std::vector<std::string> bodies = {
        "not json",
        R"({"values":[]})",
        R"({"other":{}})",
        R"({"values":{"/r":35,"/nope":1}})",
        R"({"values":{"/r":35,"/b":true}})", // hidden on this screen
        R"({"values":{"/r":35,"/s":true}})", // never shown
        R"({"values":{"/r":35,"/t":1}})",
        R"({"values":{"/r":35,"/t":"true"}})",
        R"({"values":{"/t":true,"/r":55}})",
        R"({"values":{"/t":true,"/r":5}})",
        R"({"values":{"/t":true,"/r":35.0}})",
        R"({"values":{"/t":true,"/c":3}})",
        R"({"values":{"/t":true,"/c":-1}})",
        json{{"values", many}}.dump(),
    };
    for (const auto& body : bodies) {
        INFO(body);
        int status = 0;
        fx.call(SetupRoute::ApplySettings, body, status);
        CHECK(status == 400);
        CHECK(g_order.empty());
    }
    CHECK_FALSE(fx.endpoint.can_revert());
}

TEST_CASE("web settings: revert puts back what the last POST replaced, once",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    int status = 0;
    fx.call(SetupRoute::RevertSettings, "", status);
    CHECK(status == 404);

    fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":35}})", status);
    REQUIRE(status == 200);
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":40,"/t":true,"/c":0}})", status);
    REQUIRE(status == 200);
    REQUIRE(fx.endpoint.can_revert());

    json j = fx.call(SetupRoute::RevertSettings, "", status);
    REQUIRE(status == 200);
    CHECK(g_subjects["r_subj"] == 35); // one deep: the second POST's replaced values
    CHECK(g_subjects["t_subj"] == 0);
    CHECK(g_choice == 1);
    CHECK(j["values"] == json{{"/r", 35}, {"/t", false}, {"/c", 1}});
    fx.call(SetupRoute::RevertSettings, "", status);
    CHECK(status == 404);
}

TEST_CASE("web settings: an empty POST keeps the pending revert", "[web_setup][web_settings]") {
    FakeEndpoint fx;
    int status = 0;
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":35}})", status);
    REQUIRE(status == 200);
    json j = fx.call(SetupRoute::ApplySettings, R"({"values":{}})", status);
    CHECK(status == 200);
    CHECK(j["values"] == json::object());
    CHECK(fx.endpoint.can_revert());
    fx.call(SetupRoute::RevertSettings, "", status);
    CHECK(status == 200);
    CHECK(g_subjects["r_subj"] == 20);
}

TEST_CASE("web settings: a condition that cannot be evaluated hides its row",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    fx.broken.insert("(has_c eq 0)");
    CHECK(fx.keys() == std::vector<std::string>{"/t", "/r", "/b", "/n"});
}

TEST_CASE("web settings: a revert belongs to the printer it was made on",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    int status = 0;
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":35}})", status);
    REQUIRE(status == 200);
    fx.printer = "p2";
    json j = fx.call(SetupRoute::RevertSettings, "", status);
    CHECK(status == 409);
    CHECK(j["reason"] == "printer_changed");
    CHECK(g_subjects["r_subj"] == 35);
    CHECK_FALSE(fx.endpoint.can_revert());

    fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":40}})", status);
    fx.endpoint.forget_revert();
    fx.call(SetupRoute::RevertSettings, "", status);
    CHECK(status == 404);
}

TEST_CASE("web settings: a revert leaves alone a row hidden since the change",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    int status = 0;
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/c":0,"/r":35}})", status);
    REQUIRE(status == 200);
    fx.exprs["(has_c eq 0)"] = 1;
    json j = fx.call(SetupRoute::RevertSettings, "", status);
    REQUIRE(status == 200);
    CHECK(g_choice == 0);
    CHECK(g_subjects["r_subj"] == 20);
    CHECK(j["skipped"] == json::array({"/c"}));
    CHECK(j["values"] == json{{"/r", 20}});
}

TEST_CASE("web settings: a list row reverts to the entry itself, wherever the list moved it",
          "[web_setup][web_settings]") {
    FakeEndpoint fx(true);
    int status = 0;
    fx.call(SetupRoute::GetSettings, "", status);
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/o":2}})", status);
    REQUIRE(status == 200);
    CHECK(g_o == "c");

    g_list = "x\ny\nc\nb"; // b moved from 1 to 3
    json j = fx.call(SetupRoute::RevertSettings, "", status);
    REQUIRE(status == 200);
    CHECK(g_o == "b");
    CHECK(j["values"] == json{{"/o", 3}});

    // An entry gone from the list is not put back.
    fx.call(SetupRoute::GetSettings, "", status);
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/o":0}})", status);
    REQUIRE(g_o == "x");
    g_list = "x\ny";
    j = fx.call(SetupRoute::RevertSettings, "", status);
    REQUIRE(status == 200);
    CHECK(g_o == "x");
    CHECK(j["skipped"] == json::array({"/o"}));
}

TEST_CASE("web settings: a POST into a list that changed since its GET is refused",
          "[web_setup][web_settings]") {
    FakeEndpoint fx(true);
    int status = 0;
    fx.call(SetupRoute::GetSettings, "", status);
    g_list = "a\nc"; // b gone: index 1 is c now
    json j = fx.call(SetupRoute::ApplySettings, R"({"values":{"/t":true,"/o":1}})", status);
    CHECK(status == 409);
    CHECK(j["key"] == "/o");
    CHECK(g_order.empty());
    CHECK(g_o == "b");

    fx.call(SetupRoute::GetSettings, "", status);
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/o":1}})", status);
    CHECK(status == 200);
    CHECK(g_o == "c");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "web settings: every condition on an offered real row compiles against the "
                 "subjects the app registers",
                 "[web_setup][web_settings][ui]") {
    // Each owner the Settings pages bind that SubjectInitializer brings up at startup.
    get_global_settings_panel().init_subjects();
    const SettingsEndpoint::Env env = app_settings_env();
    int checked = 0;
    for (const XmlSettingRow& r : scan_settings_rows(read_ui_xml)) {
        const bool acted = std::any_of(setting_actions().begin(), setting_actions().end(),
                                       [&r](const SettingAction& a) { return r.row == a.row; });
        if (!acted) {
            continue;
        }
        for (const std::string& cond : r.hidden_when) {
            INFO(r.page << "#" << r.row << ": " << cond);
            CHECK(env.evaluate(cond).has_value());
            ++checked;
        }
    }
    CHECK(checked > 20);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "web settings: Print Cost numbers keep the keypad's bounds and decimals, and "
                 "revert exactly",
                 "[web_setup][web_settings][ui]") {
    get_global_settings_panel().init_subjects();
    auto& sm = SettingsManager::instance();
    sm.set_cost_price_per_kg("PLA", 20.0);
    sm.set_cost_currency("USD");
    SettingsEndpoint endpoint(app_settings_env());
    auto post = [&endpoint](SetupRoute route, const std::string& body) {
        return endpoint.handle(route, body);
    };

    const SetupReply got = post(SetupRoute::GetSettings, "");
    REQUIRE(got.status == 200);
    const json j = json::parse(got.body, nullptr, false);
    const json* pla = nullptr;
    const json* currency = nullptr;
    for (const auto& g : j["groups"]) {
        for (const auto& s : g["sections"]) {
            for (const auto& v : s["settings"]) {
                if (v["key"] == "/print_cost/price_per_kg/PLA") {
                    pla = &v;
                } else if (v["key"] == "/print_cost/currency") {
                    currency = &v;
                }
            }
        }
    }
    REQUIRE(pla != nullptr);
    CHECK((*pla)["kind"] == "number");
    CHECK((*pla)["value"] == 20.0);
    CHECK((*pla)["max"] == settings::kMaxPricePerKg);
    REQUIRE(currency != nullptr);
    CHECK((*currency)["value"] == 0); // USD, the list's first code

    // Past the keypad's bound: refused, nothing changed.
    CHECK(post(SetupRoute::ApplySettings, R"({"values":{"/print_cost/price_per_kg/PLA":100001}})")
              .status == 400);
    CHECK(post(SetupRoute::ApplySettings, R"({"values":{"/print_cost/price_per_kg/PLA":-1}})")
              .status == 400);
    CHECK(post(SetupRoute::ApplySettings, R"({"values":{"/print_cost/price_per_kg/PLA":"24"}})")
              .status == 400);
    CHECK(sm.get_cost_price_per_kg("PLA") == 20.0);

    // Kept to the keypad's two decimals; the currency stored as the code the list names.
    const SetupReply set =
        post(SetupRoute::ApplySettings,
             R"({"values":{"/print_cost/price_per_kg/PLA":24.987,"/print_cost/currency":1}})");
    CHECK(set.status == 200);
    CHECK(sm.get_cost_price_per_kg("PLA") == 24.99);
    CHECK(sm.get_cost_currency() == "EUR");

    CHECK(post(SetupRoute::RevertSettings, "").status == 200);
    CHECK(sm.get_cost_price_per_kg("PLA") == 20.0);
    CHECK(sm.get_cost_currency() == "USD");
}

// The dim row saves raw seconds before a change, so a revert puts back a hand-set value
// its presets cannot show, and only what the change moved.
TEST_CASE_METHOD(LVGLUITestFixture, "web settings: a dim revert puts back the seconds it saved",
                 "[web_setup][web_settings]") {
    auto& display = DisplaySettingsManager::instance();
    const int saved_dim = display.get_display_dim_sec();
    const int saved_sleep = display.get_display_sleep_sec();
    display.set_display_sleep_sec(3600);
    display.set_display_dim_sec(290);
    const auto& actions = setting_actions();
    const auto dim_row = std::find_if(actions.begin(), actions.end(), [](const SettingAction& a) {
        return std::string(a.row) == "row_display_dim";
    });
    REQUIRE(dim_row != actions.end());
    REQUIRE(dim_row->save != nullptr);

    const Restore restore = dim_row->save();
    display.set_display_dim_sec(600);
    restore();
    const int dim = display.get_display_dim_sec();
    const int sleep = display.get_display_sleep_sec();
    display.set_display_dim_sec(saved_dim);
    display.set_display_sleep_sec(saved_sleep);

    CHECK(dim == 290);
    CHECK(sleep == 3600);
}
