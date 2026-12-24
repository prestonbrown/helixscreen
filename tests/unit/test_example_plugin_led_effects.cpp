// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "ui_nav_manager.h"
#include "ui_panel_home.h"

#include "../test_fixtures.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "display_settings_manager.h"
#include "lua_bindings.h"
#include "panel_widget_registry.h"
#include "plugin_host.h"
#include "plugin_xml_policy.h"

#include <fstream>
#include <iterator>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {

/// A seeded NavigationManager beside the per-instance printer state.
class LedFx : public XMLTestFixture {
  public:
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    LedFx() {
        DisplaySettingsManager::instance().set_animations_enabled(false);
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());
    }
    ~LedFx() override {
        drain();
        process_lvgl(100);
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }
};

/// The enabled block with the gcode permission granted and `effect` chosen.
json led_block(const std::string& effect = "rainbow") {
    json block = enabled("led-effects", {"gcode"});
    block["settings"]["led-effects"] = {{"effect", effect}};
    return block;
}

std::string text_subject(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}

/// Answers every pending call request with the queried state of one effect.
void answer_query(HostRig& rig, size_t& next, const std::string& effect, bool on) {
    const json value = query_reply({{"led_effect " + effect, {{"enabled", on}}}});
    while (next < rig.fake.requests.size()) {
        auto& r = rig.fake.requests[next++];
        if (r.kind == "call")
            r.reply(RpcResult{true, value, {}});
    }
    drain();
}

/// Delivers one object delta through the backend's status handlers.
void deliver_delta(HostRig& rig, const std::string& effect, bool on) {
    const json msg = delta_frame({{"led_effect " + effect, {{"enabled", on}}}});
    for (auto& handler : rig.fake.status)
        handler(msg);
    drain();
}

} // namespace

TEST_CASE_METHOD(LedFx, "led-effects needs the gcode permission", "[plugin][example]") {
    HostRig rig(led_block());
    rig.host->load_from("examples/plugins");
    REQUIRE(rig.info("led-effects"));
    CHECK(rig.info("led-effects")->status == PluginStatus::Loaded);

    const helix::PanelWidgetDef* def = helix::find_widget_def("led-effects__tile");
    REQUIRE(def);
    CHECK(def->category == helix::WidgetCategory::Plugins);
    CHECK(def->colspan == 2); // one cell, in tracks
    CHECK(def->rowspan == 2);
    CHECK(def->max_colspan == 4); // grows to two cells, one row
    CHECK(def->max_rowspan == 2);

    // Loading already ran the policy; one explicit pass keeps that contract named.
    std::ifstream in("examples/plugins/led-effects/ui/led-effects__tile.xml");
    REQUIRE(in);
    std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(check_plugin_xml("led-effects", {"led-effects__tile"}, xml) == std::string());

    // Granted nothing, the manifest's gcode ask parks the plugin before main.lua runs.
    HostRig denied(enabled("led-effects", {}));
    denied.host->load_from("examples/plugins");
    REQUIRE(denied.info("led-effects"));
    CHECK(denied.info("led-effects")->status == PluginStatus::NeedsApproval);
    CHECK(denied.host->runtime("led-effects") == nullptr);
}

TEST_CASE_METHOD(LedFx, "a tap toggles through helix.gcode", "[plugin][example]") {
    HostRig rig(led_block());
    rig.host->load_from("examples/plugins");
    size_t next = 0;
    answer_query(rig, next, "rainbow", false); // Off

    rig.host->dispatch_event("led-effects__toggle");
    REQUIRE(rig.fake.requests.size() == 2);
    CHECK(rig.fake.requests[1].kind == "gcode");
    CHECK(rig.fake.requests[1].a == "SET_LED_EFFECT EFFECT=rainbow");
    rig.fake.requests[1].reply(RpcResult{true, {}, {}});
    deliver_delta(rig, "rainbow", true);
    CHECK(text_subject("led-effects__state") == "On");

    rig.host->dispatch_event("led-effects__toggle");
    REQUIRE(rig.fake.requests.size() == 3);
    CHECK(rig.fake.requests[2].kind == "gcode");
    CHECK(rig.fake.requests[2].a == "SET_LED_EFFECT EFFECT=rainbow STOP=1");
}

TEST_CASE_METHOD(LedFx, "an unsafe effect name sends nothing", "[plugin][example]") {
    HostRig rig(led_block());
    rig.host->load_from("examples/plugins");
    size_t next = 0;
    answer_query(rig, next, "rainbow", false);

    REQUIRE(rig.host->set_setting("led-effects", "effect", "rainbow\nFIRMWARE_RESTART"));
    CHECK(text_subject("led-effects__effect") == "Invalid name");
    CHECK(rig.fake.object_sets.back().second == json::object()); // old subscription cancelled

    const size_t before = rig.fake.requests.size();
    rig.host->dispatch_event("led-effects__toggle");
    drain();
    CHECK(rig.fake.requests.size() == before); // the name never reaches G-code
    CHECK(text_subject("led-effects__state") == "Off");
}

// demo-dryer needs a dryer sink and loads in its own file.
TEST_CASE_METHOD(LedFx, "every example plugin loads", "[plugin][example]") {
    const std::vector<std::pair<std::string, std::vector<std::string>>> plugins = {
        {"ambient-tile", {"http"}},  {"calibration-bridge", {"http", "moonraker_write"}},
        {"led-effects", {"gcode"}},  {"maintenance-meter", {"storage"}},
        {"print-watcher", {"http"}}, {"temp-spark", {}},
    };
    HostRig rig(enabled_all(plugins));
    rig.host->load_from("examples/plugins");
    for (const auto& plugin : plugins) {
        CAPTURE(plugin.first);
        REQUIRE(rig.info(plugin.first));
        CHECK(rig.info(plugin.first)->status == PluginStatus::Loaded);
    }
}

#endif // HELIX_HAS_PLUGINS
