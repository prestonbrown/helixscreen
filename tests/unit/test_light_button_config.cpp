// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "config.h"
#include "led/led_devices.h"
#include "light_button_config.h"
#include "panel_widget_config.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

nlohmann::json entry(const std::string& id, bool placed, nlohmann::json config = nullptr) {
    nlohmann::json e = {
        {"id", id},     {"enabled", placed}, {"col", placed ? 0 : -1}, {"row", placed ? 0 : -1},
        {"colspan", 2}, {"rowspan", 2}};
    if (!config.is_null()) {
        e["config"] = config;
    }
    return e;
}

PanelWidgetConfig load_panel(const std::string& panel_id, const nlohmann::json& widgets) {
    auto* cfg = Config::get_instance();
    // Multi-page format, matching test_widget_catalog_placement.cpp's make_layout():
    // a flat array with no entry holding a grid position reads as a pre-grid
    // config and is replaced wholesale by PanelWidgetConfig::load(), which would
    // mask exactly the placement states these tests construct.
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id,
                             {{"main_page_index", 0},
                              {"next_page_id", 1},
                              {"pages", {{{"id", "main"}, {"widgets", widgets}}}}});
    PanelWidgetConfig pc(panel_id, *cfg);
    pc.load();
    return pc;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "home_light_button_keys: the key of each placed button",
                 "[led][light_button]") {
    struct Row {
        const char* panel;
        nlohmann::json button;
        const char* pending;
        std::vector<std::string> keys;
    };
    const Row rows[] = {
        {"t_lb_keys", entry("led", true, {{"led", "neopixel a"}}), "all", {"neopixel a"}},
        {"t_lb_pending", entry("led", true), "all", {"all"}},
        {"t_lb_pending_none", entry("led", true), "", {""}},
        {"t_lb_unplaced", entry("led", false), "all", {}},
    };
    for (const Row& row : rows) {
        INFO(row.panel);
        auto pc = load_panel(row.panel, nlohmann::json::array({row.button}));
        CHECK(home_light_button_keys(pc, row.pending) == row.keys);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "adopt_pending_light_button: fills unset buttons once, never a chosen one",
                 "[led][light_button]") {
    auto* cfg = Config::get_instance();
    nlohmann::json second = entry("led:1", true, {{"led", "neopixel b"}});
    second["col"] = 2;
    auto pc = load_panel("t_lb_two", nlohmann::json::array({entry("led", true), second}));
    CHECK(home_light_button_keys(pc, "all") == std::vector<std::string>{"all", "neopixel b"});

    cfg->set(cfg->df() + led::kLightButtonPendingPath, std::string("neopixel a"));
    CHECK(adopt_pending_light_button(*cfg, pc));
    CHECK(pc.get_widget_config("led")["led"] == "neopixel a");
    CHECK(pc.get_widget_config("led:1")["led"] == "neopixel b");
    CHECK(cfg->try_get_json(cfg->df() + led::kLightButtonPendingPath)->is_null());
    CHECK_FALSE(adopt_pending_light_button(*cfg, pc));

    // With every button chosen, a staged selection changes nothing.
    cfg->set(cfg->df() + led::kLightButtonPendingPath, std::string("all"));
    CHECK_FALSE(adopt_pending_light_button(*cfg, pc));
    CHECK(pc.get_widget_config("led")["led"] == "neopixel a");
    CHECK(pc.get_widget_config("led:1")["led"] == "neopixel b");
}
