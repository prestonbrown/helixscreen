// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_settings.cpp
 * @brief Web Setup's settings API: the settings pages' XML read as the browser's
 * structure, every row on them decided (acted on or excluded), and the endpoint's
 * all-or-nothing apply and one-deep revert.
 */

#include "web_setup_settings.h"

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
    const std::vector<XmlSettingRow> rows = scan_settings_rows(read_ui_xml);
    REQUIRE(rows.size() > 30);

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
        CHECK((names.count(e.name) + pages.count(e.name)) == 1);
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
    <setting_action_row name="row_system" label="System" callback="y"/>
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
    <setting_toggle_row name="row_nested" label="$what" subject="n_subj"/>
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
    CHECK(nested->hidden_when == std::vector<std::string>{"(grp eq 0)"});

    const auto* o = row_named(rows, "row_o");
    REQUIRE(o != nullptr);
    CHECK(o->group == "helixscreen");
    CHECK(o->options_subject == "o_list");
}

// ---------------------------------------------------------------------------
// The endpoint
// ---------------------------------------------------------------------------

namespace {

std::map<std::string, int> g_subjects;
std::vector<std::string> g_order;
int g_choice = 0;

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
};
const std::vector<ExcludedRow> kFakeExcluded = {{"settings_system_overlay", "not offered"}};

struct FakeEndpoint {
    std::map<std::string, int> exprs;
    int refreshes = 0;
    SettingsEndpoint endpoint;
    FakeEndpoint() : endpoint(make_env(this)) {
        g_subjects = {{"t_subj", 0}, {"r_subj", 20}};
        g_order.clear();
        g_choice = 1;
    }
    static SettingsEndpoint::Env make_env(FakeEndpoint* self) {
        SettingsEndpoint::Env env;
        env.read_xml = fake_read;
        env.actions = &kFakeActions;
        env.excluded = &kFakeExcluded;
        env.translate = [](const std::string& s) { return "tr:" + s; };
        // Only the conditions a case sets evaluate; any other one cannot, and shows.
        env.evaluate = [self](const std::string& e) -> std::optional<int> {
            if (e == "1") {
                return 1;
            }
            const auto it = self->exprs.find(e);
            return it == self->exprs.end() ? std::nullopt : std::optional<int>(it->second);
        };
        env.subject_int = [](const std::string& s) -> std::optional<int> {
            const auto it = g_subjects.find(s);
            return it == g_subjects.end() ? std::nullopt : std::optional<int>(it->second);
        };
        env.subject_string = [](const std::string&) { return std::optional<std::string>(); };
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
