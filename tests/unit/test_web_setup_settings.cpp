// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_settings.cpp
 * @brief Web Setup's settings API: coverage of every manager's table, the rows'
 * anchors in the settings pages' XML, and the endpoint's all-or-nothing apply and
 * one-deep revert.
 */

#include "audio_settings_manager.h"
#include "display_settings_manager.h"
#include "input_settings_manager.h"
#include "remote_screen_settings_manager.h"
#include "safety_settings_manager.h"
#include "settings_manager.h"
#include "system_settings_manager.h"
#include "web_setup_settings.h"

#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

std::optional<std::string> read_ui_xml(const std::string& stem) {
    std::ifstream in("ui_xml/" + stem + ".xml", std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<settings::TableView> all_tables() {
    return {DisplaySettingsManager::persisted_table(),
            InputSettingsManager::persisted_table(),
            SystemSettingsManager::persisted_table(),
            AudioSettingsManager::persisted_table(),
            SettingsManager::persisted_table(),
            SafetySettingsManager::persisted_table(),
            RemoteScreenSettingsManager::persisted_table()};
}

} // namespace

TEST_CASE("web settings: every manager table row is a web row or excluded with a reason",
          "[web_setup][web_settings]") {
    std::set<std::string> web;
    for (const WebSetting& row : web_settings()) {
        CHECK(web.insert(row.key).second); // one row per key
    }
    std::set<std::string> excluded;
    for (const ExcludedSetting& e : excluded_settings()) {
        INFO(e.key);
        CHECK(std::string(e.reason).size() > 0);
        CHECK(excluded.insert(e.key).second);
        CHECK(web.count(e.key) == 0);
    }
    std::set<std::string> table_keys;
    for (const settings::TableView& table : all_tables()) {
        for (const settings::PersistedSetting& s : table) {
            table_keys.insert(s.json_path);
            INFO(s.json_path);
            CHECK((web.count(s.json_path) + excluded.count(s.json_path)) == 1);
        }
    }
    // An exclusion names a real setting, so the list cannot hide a typo.
    for (const std::string& key : excluded) {
        INFO(key);
        CHECK(table_keys.count(key) == 1);
    }
}

TEST_CASE("web settings: every row is anchored to its settings page's XML",
          "[web_setup][web_settings]") {
    // The real rows with a stand-in getter: this case reads XML, not the managers.
    std::vector<WebSetting> rows = web_settings();
    for (WebSetting& row : rows) {
        row.get = [] { return 0; };
    }
    SettingsEndpoint::Env env;
    env.rows = &rows;
    env.read_xml = read_ui_xml;
    env.translate = [](const std::string& s) { return s; };
    SettingsEndpoint endpoint(env);
    for (const WebSetting& row : web_settings()) {
        INFO(row.key << " -> " << row.row_file << "#" << row.row);
        REQUIRE(std::string(row.page).rfind("settings_", 0) == 0);
        const auto page = read_ui_xml(row.page);
        REQUIRE(page.has_value());
        // The row lives on the page itself or in a row component the page includes.
        CHECK((std::string(row.row_file) == row.page ||
               page->find(std::string("<") + row.row_file) != std::string::npos));
        const auto file = read_ui_xml(row.row_file);
        REQUIRE(file.has_value());
        const auto attrs = xml_named_attributes(*file, row.row);
        REQUIRE(attrs.has_value());
        CHECK_FALSE(attrs->at("label").empty());
    }
    // Every row the XML anchors makes it into GET (none is dropped as unreadable).
    const SetupReply r = endpoint.handle(SetupRoute::GetSettings, "");
    REQUIRE(r.status == 200);
    const json j = json::parse(r.body, nullptr, false);
    size_t shown = 0;
    for (const auto& group : j["groups"]) {
        CHECK_FALSE(group["name"].get<std::string>().empty());
        for (const auto& section : group["sections"]) {
            CHECK_FALSE(section["name"].get<std::string>().empty());
            shown += section["settings"].size();
        }
    }
    CHECK(shown == web_settings().size());
}

namespace {

int g_toggle = 0;
int g_range = 10;
int g_choice = 0;
std::vector<std::string> g_order;

const char* fake_options() {
    return "Low\nHigh";
}

const std::vector<WebSetting> kFakeRows = {
    {"/t", "screen", "settings_fake", "settings_fake", "row_t", SettingKind::Toggle, "", nullptr,
     nullptr, [] { return g_toggle; },
     [](int v) {
         g_toggle = v;
         g_order.push_back("/t");
     }},
    {"/r", "screen", "settings_fake", "settings_fake", "row_r", SettingKind::Range, "ms", nullptr,
     nullptr, [] { return g_range; },
     [](int v) {
         g_range = v;
         g_order.push_back("/r");
     }},
    {"/c", "printer", "settings_fake", "settings_fake", "row_c", SettingKind::Choice, "",
     [](int i) { return i * 30; }, nullptr, [] { return g_choice; },
     [](int v) {
         g_choice = v;
         g_order.push_back("/c");
     }},
    {"/o", "printer", "settings_fake", "settings_fake", "row_o", SettingKind::Choice, "", nullptr,
     &fake_options, [] { return 0; }, [](int) {}},
};

const char* const kFakeXml = R"(<component>
  <view name="settings_fake" extends="overlay_panel" title="Fake &amp; Page">
    <!-- <setting_toggle_row name="row_t" label="Commented out"/> -->
    <setting_toggle_row name="row_t" label="Toggle It" description="On &amp; off"/>
    <setting_slider_row name="row_r" label="Range" min="10" max="50" step="5"/>
    <setting_dropdown_row name="row_c" label="Choice"
                          options="Never&#10;Soon&#10;Later" options_tag="Never&#10;Soon&#10;Later"/>
    <setting_dropdown_row name="row_o" label="Built in C++" options=""/>
  </view>
</component>)";

const char* const kFakeHub = R"(<setting_group name="group_screen">
  <setting_group_header title="SCREEN"/></setting_group>
<setting_group name="group_printer"><setting_group_header title="PRINTER"/></setting_group>)";

struct FakeEndpoint {
    SettingsEndpoint endpoint;
    FakeEndpoint() : endpoint(make_env()) {
        g_toggle = 0;
        g_range = 10;
        g_choice = 0;
        g_order.clear();
    }
    static SettingsEndpoint::Env make_env() {
        SettingsEndpoint::Env env;
        env.rows = &kFakeRows;
        env.read_xml = [](const std::string& stem) -> std::optional<std::string> {
            if (stem == "settings_fake") {
                return std::string(kFakeXml);
            }
            if (stem == "settings_panel") {
                return std::string(kFakeHub);
            }
            return std::nullopt;
        };
        env.translate = [](const std::string& s) { return s.empty() ? s : "tr:" + s; };
        return env;
    }
    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        status = r.status;
        return r.body.empty() ? json() : json::parse(r.body, nullptr, false);
    }
};

} // namespace

TEST_CASE("web settings: GET reads labels, bounds and options from the row's XML, translated",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    g_range = 25;
    int status = 0;
    json j = fx.call(SetupRoute::GetSettings, "", status);
    REQUIRE(status == 200);
    CHECK(j["can_revert"] == false);
    REQUIRE(j["groups"].size() == 2);
    CHECK(j["groups"][0]["id"] == "screen");
    CHECK(j["groups"][0]["name"] == "tr:SCREEN");
    const json& section = j["groups"][0]["sections"][0];
    CHECK(section["name"] == "tr:Fake & Page");
    const json& t = section["settings"][0];
    CHECK(t["key"] == "/t");
    CHECK(t["kind"] == "toggle");
    CHECK(t["label"] == "tr:Toggle It");
    CHECK(t["description"] == "tr:On & off");
    CHECK(t["value"] == false);
    const json& r = section["settings"][1];
    CHECK(r["kind"] == "range");
    CHECK(r["min"] == 10);
    CHECK(r["max"] == 50);
    CHECK(r["step"] == 5);
    CHECK(r["unit"] == "ms");
    CHECK(r["value"] == 25);
    const json& c = j["groups"][1]["sections"][0]["settings"][0];
    CHECK(c["options"] == json::array({{{"value", 0}, {"label", "tr:Never"}},
                                       {{"value", 30}, {"label", "tr:Soon"}},
                                       {{"value", 60}, {"label", "tr:Later"}}}));
    const json& o = j["groups"][1]["sections"][0]["settings"][1];
    REQUIRE(o["options"].size() == 2);
    CHECK(o["options"][1]["label"] == "tr:High");
}

TEST_CASE("web settings: a valid POST sets every value in order and answers them read back",
          "[web_setup][web_settings]") {
    FakeEndpoint fx;
    int status = 0;
    json j =
        fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":35,"/t":true,"/c":60}})", status);
    REQUIRE(status == 200);
    CHECK(g_order == std::vector<std::string>{"/r", "/t", "/c"});
    CHECK(j["values"] == json{{"/r", 35}, {"/t", true}, {"/c", 60}});
    CHECK(g_toggle == 1);
}

TEST_CASE("web settings: one bad value refuses the whole POST", "[web_setup][web_settings]") {
    FakeEndpoint fx;
    json many = json::object();
    for (size_t i = 0; i <= kMaxSettingValues; ++i) {
        many["/k" + std::to_string(i)] = 1;
    }
    const std::vector<std::string> bodies = {
        "not json",
        R"({"values":[]})",
        R"({"other":{}})",
        R"({"values":{"/r":35,"/nope":1}})",
        R"({"values":{"/r":35,"/t":1}})",
        R"({"values":{"/r":35,"/t":"true"}})",
        R"({"values":{"/t":true,"/r":55}})",
        R"({"values":{"/t":true,"/r":5}})",
        R"({"values":{"/t":true,"/r":37}})",
        R"({"values":{"/t":true,"/r":35.0}})",
        R"({"values":{"/t":true,"/c":45}})",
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
    fx.call(SetupRoute::ApplySettings, R"({"values":{"/r":40,"/t":true}})", status);
    REQUIRE(status == 200);
    REQUIRE(fx.endpoint.can_revert());

    json j = fx.call(SetupRoute::RevertSettings, "", status);
    REQUIRE(status == 200);
    CHECK(g_range == 35); // one deep: the second POST's replaced values
    CHECK(g_toggle == 0);
    CHECK(j["values"] == json{{"/r", 35}, {"/t", false}});
    fx.call(SetupRoute::RevertSettings, "", status);
    CHECK(status == 404);
}
