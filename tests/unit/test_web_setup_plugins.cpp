// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_plugins.cpp
 * @brief Web Setup's plugin routes against a real PluginHost over the fixture plugins.
 */

#include "web_setup_files.h"
#include "web_setup_plugins.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;

TEST_CASE("web_setup plugins: a plugin's output is its tagged lines, newest kept, redacted",
          "[web_setup][plugins]") {
    const std::string log = "[a] [plugin hello] one\n"
                            "[b] app line\n"
                            "[c] [plugin hello] two\n"
                            "[d] [plugin hello] three\n"
                            "[e] [plugin hello-two] not mine\n";
    const auto upper = [](const std::string& s) { return "<" + s + ">"; };
    CHECK(plugin_log_lines(log, "hello", 2, upper) ==
          "<[c] [plugin hello] two>\n<[d] [plugin hello] three>\n");
    CHECK(plugin_log_lines(log, "hello-two", 10, upper) == "<[e] [plugin hello-two] not mine>\n");
    CHECK(plugin_log_lines(log, "nobody", 10, upper).empty());
}

TEST_CASE("web_setup files: a query parameter is read by its whole name", "[web_setup][files]") {
    CHECK(query_param("id=hello&lines=5", "id") == "hello");
    CHECK(query_param("xid=no&id=yes", "id") == "yes");
    CHECK(query_param("id", "id").empty());
    CHECK(query_param("", "id").empty());
}

#if HELIX_HAS_PLUGINS

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "plugin_host.h"

using namespace helix::plugin;
using namespace helix::plugin::test;
using nlohmann::json;

namespace {

constexpr const char* kPluginsDir = "tests/fixtures/plugins";

class PluginsFx : public LVGLUITestFixture {
  public:
    std::unique_ptr<HostRig> rig;
    std::unique_ptr<PluginsEndpoint> ep;
    std::string ring;

    void open(json initial = json::object()) {
        rig = std::make_unique<HostRig>(std::move(initial));
        rig->host->load_from(kPluginsDir);
        PluginsEndpoint::Env env;
        env.host = [this] { return rig->host.get(); };
        env.ring_tail = [this](int) { return ring; };
        env.redact_line = [](const std::string& s) { return s; };
        ep = std::make_unique<PluginsEndpoint>(std::move(env));
    }
    ~PluginsFx() override {
        if (rig) {
            rig->host->unload_all();
        }
        drain();
    }

    json call(SetupRoute route, const json& body, int& status) {
        const SetupReply r = ep->handle(route, body.dump(), "");
        status = r.status;
        return json::parse(r.body, nullptr, false);
    }
    json get_one(const std::string& id) {
        int status = 0;
        const json all = call(SetupRoute::GetPlugins, json::object(), status);
        REQUIRE(status == 200);
        for (const auto& p : all["plugins"]) {
            if (p["id"] == id) {
                return p;
            }
        }
        FAIL("no plugin " << id);
        return {};
    }
};

} // namespace

TEST_CASE_METHOD(PluginsFx, "web_setup plugins: enabling asks for exactly the consent shown",
                 "[web_setup][plugins]") {
    open();
    const json hello = get_one("hello");
    CHECK(hello["status"] == "disabled");
    CHECK(hello["action"] == "consent");
    CHECK(hello["consent"]["permissions"] == json::array({"gcode"}));
    CHECK(hello["consent"]["message"].get<std::string>().find("Hello 1.0.0") == 0);
    CHECK(hello["settings"].empty()); // only a loaded plugin's settings are offered

    int status = 0;
    // An approval that is not the set enabling grants changes nothing.
    call(SetupRoute::EnablePlugin, {{"id", "hello"}, {"permissions", json::array()}}, status);
    CHECK(status == 409);
    call(SetupRoute::EnablePlugin, {{"id", "hello"}}, status);
    CHECK(status == 409);
    CHECK(rig->info("hello")->status == PluginStatus::Disabled);

    const json on =
        call(SetupRoute::EnablePlugin, {{"id", "hello"}, {"permissions", {"gcode"}}}, status);
    CHECK(status == 200);
    CHECK(on["status"] == "loaded");
    CHECK(rig->info("hello")->status == PluginStatus::Loaded);
    CHECK(rig->block["enabled"]["hello"]["permissions"] == json::array({"gcode"}));

    call(SetupRoute::DisablePlugin, {{"id", "hello"}}, status);
    CHECK(status == 200);
    CHECK(rig->info("hello")->status == PluginStatus::Disabled);
}

TEST_CASE_METHOD(PluginsFx, "web_setup plugins: an update asks only for the new permissions",
                 "[web_setup][plugins]") {
    open(enabled("hello", {})); // granted nothing: gcode is new
    REQUIRE(rig->info("hello")->status == PluginStatus::NeedsApproval);
    const json hello = get_one("hello");
    CHECK(hello["action"] == "consent");
    CHECK(hello["consent"]["message"].get<std::string>().find("new permissions") !=
          std::string::npos);
    int status = 0;
    call(SetupRoute::EnablePlugin, {{"id", "hello"}, {"permissions", {"gcode"}}}, status);
    CHECK(status == 200);
    CHECK(rig->info("hello")->status == PluginStatus::Loaded);
}

TEST_CASE_METHOD(PluginsFx, "web_setup plugins: settings go through the plugin's own rule",
                 "[web_setup][plugins]") {
    open(enabled("widget-demo", {}));
    REQUIRE(rig->info("widget-demo")->status == PluginStatus::Loaded);
    const json demo = get_one("widget-demo");
    CHECK(demo["action"] == "on");
    std::vector<std::string> keys;
    for (const auto& s : demo["settings"]) {
        keys.push_back(s["key"]);
    }
    // The action button and the info readout are not offered.
    CHECK(keys == std::vector<std::string>{"enabled", "step", "ratio", "mode", "name"});
    CHECK(demo["settings"][1]["value"] == 5);
    CHECK(demo["settings"][1]["max"] == 20);

    int status = 0;
    json r = call(SetupRoute::SetPluginSetting,
                  {{"id", "widget-demo"}, {"key", "step"}, {"value", 7}}, status);
    CHECK(status == 200);
    CHECK(r["value"] == 7);
    CHECK(get_one("widget-demo")["settings"][1]["value"] == 7);

    for (const json& bad : {json{{"id", "widget-demo"}, {"key", "step"}, {"value", 99}},
                            json{{"id", "widget-demo"}, {"key", "mode"}, {"value", "z"}},
                            json{{"id", "widget-demo"}, {"key", "ping"}, {"value", true}},
                            json{{"id", "widget-demo"}, {"key", "nope"}, {"value", 1}}}) {
        INFO(bad.dump());
        r = call(SetupRoute::SetPluginSetting, bad, status);
        CHECK(status == 400);
        CHECK(r["key"] == bad["key"]);
    }
    CHECK(get_one("widget-demo")["settings"][1]["value"] == 7);

    // Not loaded: nothing to configure, as on the touchscreen.
    call(SetupRoute::SetPluginSetting, {{"id", "hello"}, {"key", "greeting"}, {"value", "yo"}},
         status);
    CHECK(status == 409);
}

TEST_CASE_METHOD(PluginsFx, "web_setup plugins: a bad id or unknown plugin changes nothing",
                 "[web_setup][plugins]") {
    open();
    int status = 0;
    call(SetupRoute::EnablePlugin, {{"id", "../etc"}, {"permissions", json::array()}}, status);
    CHECK(status == 400);
    call(SetupRoute::DisablePlugin, {{"id", "missing-one"}}, status);
    CHECK(status == 404);
    CHECK(ep->handle(SetupRoute::GetPluginLog, "", "id=../x").status == 400);
    CHECK(ep->handle(SetupRoute::EnablePlugin, "not json", "").status == 400);
}

#endif // HELIX_HAS_PLUGINS
