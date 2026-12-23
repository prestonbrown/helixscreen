// SPDX-License-Identifier: GPL-3.0-or-later

#include "config.h"
#include "test_helpers/config_migration_fixture.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class MigrationV21Fixture : public helix::test::ConfigMigrationFixture {
  protected:
    static std::string p(const char* printer, const std::string& leaf) {
        return std::string("/printers/") + printer + "/" + leaf;
    }
};

/// A v20 config with two printers, both carrying divergent scanner settings,
/// plus the mixed-map non-printer sibling that every printer iteration has to
/// skip.
json v20_two_printers() {
    return json{
        {"config_version", 20},
        {"active_printer_id", "voronv2"},
        {"appearance", {{"toolhead_style", 5}, {"show_widget_labels", true}}},
        {"detection", {{"enabled", false}, {"policy_u1", 1}}},
        {"console", {{"filter_temps", false}, {"filter_user_add", json::array({"prefix:KEEP"})}}},
        {"printers",
         {{"show_printer_switcher", true},
          {"voronv2",
           {{"moonraker_host", "192.168.1.112"},
            {"scanner",
             {{"usb_vendor_product", "1a2b:3c4d"},
              {"usb_device_name", "Active Scanner"},
              {"bt_address", "AA:BB:CC:DD:EE:FF"},
              {"keymap", "qwertz"}}}}},
          {"prusamk4",
           {{"moonraker_host", "192.168.1.113"},
            {"scanner",
             {{"usb_vendor_product", "9999:8888"},
              {"usb_device_name", "Inactive Scanner"},
              {"keymap", "azerty"}}}}}}}};
}

} // namespace

TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: re-scopes all four settings from a v20 config",
                 "[config][migration]") {
    write_and_init(v20_two_printers());

    REQUIRE(config.get<int>("/config_version") == kCurrentConfigVersion);

    // 1. toolhead_style copied to EVERY printer, root key retired.
    CHECK(config.get<int>(p("voronv2", "appearance/toolhead_style"), -1) == 5);
    CHECK(config.get<int>(p("prusamk4", "appearance/toolhead_style"), -1) == 5);
    CHECK_FALSE(config.exists("/appearance/toolhead_style"));
    // The sibling that did NOT change scope is still at the root.
    CHECK(config.get<bool>("/appearance/show_widget_labels", false) == true);

    // 2. policy_u1 copied to EVERY printer, root key retired; the master
    //    toggle beside it deliberately stays global.
    CHECK(config.get<int>(p("voronv2", "detection/policy_u1"), -1) == 1);
    CHECK(config.get<int>(p("prusamk4", "detection/policy_u1"), -1) == 1);
    CHECK_FALSE(config.exists("/detection/policy_u1"));
    CHECK(config.get<bool>("/detection/enabled", true) == false);

    // 3. Scanner lifted from the ACTIVE printer; both printer nodes dropped.
    CHECK(config.get<std::string>("/scanner/usb_vendor_product", "") == "1a2b:3c4d");
    CHECK(config.get<std::string>("/scanner/usb_device_name", "") == "Active Scanner");
    CHECK(config.get<std::string>("/scanner/bt_address", "") == "AA:BB:CC:DD:EE:FF");
    CHECK(config.get<std::string>("/scanner/keymap", "") == "qwertz");
    CHECK_FALSE(config.exists(p("voronv2", "scanner")));
    CHECK_FALSE(config.exists(p("prusamk4", "scanner")));

    // 4. Console user filters are untouched, they became the global layer.
    const std::vector<std::string> kept_filters{"prefix:KEEP"};
    CHECK(config.get<std::vector<std::string>>("/console/filter_user_add", {}) == kept_filters);
    CHECK_FALSE(config.exists(p("voronv2", "console/filter_user_add")));
    CHECK(config.get<bool>("/console/filter_temps", true) == false);

    // Unrelated per-printer data survived the rewrite of those nodes.
    CHECK(config.get<std::string>(p("voronv2", "moonraker_host"), "") == "192.168.1.112");
    CHECK(config.get<std::string>(p("prusamk4", "moonraker_host"), "") == "192.168.1.113");
}

// Migrations run before init() resolves the active printer, so a dangling id
// falls back to the first printer object, never to show_printer_switcher.
TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: only one printer's scanner values are taken",
                 "[config][migration]") {
    json v20 = v20_two_printers();
    v20["active_printer_id"] = GENERATE(as<std::string>{}, "prusamk4", "deleted-printer");
    CAPTURE(v20["active_printer_id"].dump());
    write_and_init(v20);

    CHECK(config.get<std::string>("/scanner/usb_vendor_product", "") == "9999:8888");
    CHECK(config.get<std::string>("/scanner/usb_device_name", "") == "Inactive Scanner");
    CHECK(config.get<std::string>("/scanner/keymap", "") == "azerty");
    // prusamk4 has no bt_address, and the other printer's must not fill in.
    CHECK_FALSE(config.exists("/scanner/bt_address"));
    CHECK_FALSE(config.exists(p("voronv2", "scanner")));
    CHECK_FALSE(config.exists(p("prusamk4", "scanner")));
    CHECK(config.get<bool>("/printers/show_printer_switcher", false) == true);
}

TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: an existing per-printer value is never overwritten",
                 "[config][migration]") {
    // Downgrade-then-upgrade, or a hand-edited config: the printer already has
    // its own toolhead style. The root value must not stomp it, while printers
    // without one still get the copy.
    json v20 = {{"config_version", 20},
                {"active_printer_id", "voronv2"},
                {"appearance", {{"toolhead_style", 5}}},
                {"printers",
                 {{"voronv2", {{"appearance", {{"toolhead_style", 2}}}}},
                  {"prusamk4", {{"moonraker_host", "192.168.1.113"}}}}}};
    write_and_init(v20);

    CHECK(config.get<int>(p("voronv2", "appearance/toolhead_style"), -1) == 2);
    CHECK(config.get<int>(p("prusamk4", "appearance/toolhead_style"), -1) == 5);
    CHECK_FALSE(config.exists("/appearance/toolhead_style"));
}

// A migration that throws leaves the config unstamped and retries every boot.
TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: survives missing keys, null leaves and wrong types",
                 "[config][migration]") {
    SECTION("no usable printers map") {
        const bool absent = GENERATE(true, false);
        CAPTURE(absent);
        json v20 = {{"config_version", 20},
                    {"active_printer_id", "voronv2"},
                    {"appearance", {{"toolhead_style", 4}}}};
        if (!absent) {
            v20["printers"] = json::array({"voronv2"});
        }
        REQUIRE_NOTHROW(write_and_init(v20));
        CHECK(config.get<int>("/config_version") == kCurrentConfigVersion);
        if (absent) {
            // Nothing to fan out into, so the root value is kept for a later boot.
            CHECK(config.get<int>("/appearance/toolhead_style", -1) == 4);
        }
    }

    SECTION("null leaves where values are expected") {
        json v20 = {{"config_version", 20},
                    {"active_printer_id", "voronv2"},
                    {"appearance", {{"toolhead_style", nullptr}}},
                    {"detection", {{"policy_u1", nullptr}}},
                    {"printers", {{"voronv2", {{"scanner", {{"keymap", nullptr}}}}}}}};
        REQUIRE_NOTHROW(write_and_init(v20));
        CHECK(config.get<int>("/config_version") == kCurrentConfigVersion);
        // A null is absent: nothing is copied and no null is propagated.
        CHECK_FALSE(config.exists(p("voronv2", "appearance/toolhead_style")));
        CHECK_FALSE(config.exists("/scanner/keymap"));
    }

    SECTION("wrong-typed nodes where objects are expected") {
        json v20 = {{"config_version", 20},
                    {"active_printer_id", "voronv2"},
                    {"appearance", "not-an-object"},
                    {"detection", 42},
                    {"printers", {{"voronv2", {{"scanner", "not-an-object"}}}}}};
        REQUIRE_NOTHROW(write_and_init(v20));
        CHECK(config.get<int>("/config_version") == kCurrentConfigVersion);
        CHECK_FALSE(config.exists(p("voronv2", "scanner")));
    }
}

// v23 -> v24 tags every saved home layout. It runs before any screen size is known,
// so coordinates, spans, order and hides stay intact for the first grid build to
// port (test_layout_port.cpp), and the old grid's row cache moves onto the panel.

namespace {

class MigrationV24Fixture : public helix::test::ConfigMigrationFixture {
  protected:
    /// The multi-page panel_widgets shape, wrapping one page of widgets.
    static json home(std::initializer_list<json> widgets) {
        return json{{"main_page_index", 0},
                    {"next_page_id", 1},
                    {"pages", json::array({json{{"id", "main"}, {"widgets", json(widgets)}}})}};
    }

    json widgets_of(const char* printer = "default") const {
        return config.get<json>(
            std::string("/printers/") + printer + "/panel_widgets/home/pages/0/widgets", json());
    }

    json panel_of(const char* printer = "default") const {
        return config.get<json>(std::string("/printers/") + printer + "/panel_widgets/home",
                                json());
    }
};

} // namespace

TEST_CASE_METHOD(MigrationV24Fixture,
                 "Config migration v24: preserves every coordinate and span on every printer",
                 "[config][migration][24]") {
    const json layout = home({{{"id", "printer_image"},
                               {"enabled", true},
                               {"col", 0},
                               {"row", 0},
                               {"colspan", 2},
                               {"rowspan", 2}},
                              {{"id", "tips"},
                               {"enabled", true},
                               {"col", 2},
                               {"row", 0},
                               {"colspan", 4},
                               {"rowspan", 2}}});
    const json printer = {{"panel_widgets", {{"home", layout}}}};
    write_and_init({{"config_version", 23},
                    {"active_printer_id", "default"},
                    {"printers", {{"default", printer}, {"printer-2", printer}}}});

    CHECK(config.get<int>("/config_version", 0) == helix::kCurrentConfigVersion);
    for (const char* id : {"default", "printer-2"}) {
        INFO("printer " << id);
        CHECK(widgets_of(id) == layout["pages"][0]["widgets"]);
        // Marked as cell counts, or the first grid build reads them as tracks.
        CHECK(panel_of(id)["layout_units"] == "cells_v21");
    }
}

TEST_CASE_METHOD(MigrationV24Fixture,
                 "Config migration v24: a user trash keeps its hide, an engine disable does not",
                 "[config][migration][24]") {
    write_and_init({{"config_version", 23},
                    {"active_printer_id", "default"},
                    {"printers",
                     {{"default",
                       {{"panel_widgets",
                         {{"home", home({{{"id", "tips"},
                                          {"enabled", false},
                                          {"col", 2},
                                          {"row", 0},
                                          {"colspan", 4},
                                          {"rowspan", 2}},
                                         {{"id", "fan_stack"},
                                          {"enabled", false},
                                          {"col", -1},
                                          {"row", -1},
                                          {"colspan", 1},
                                          {"rowspan", 1}},
                                         {{"id", "led"},
                                          {"enabled", true},
                                          {"col", 3},
                                          {"row", 2},
                                          {"colspan", 1},
                                          {"rowspan", 1}}})}}}}}}}});

    auto widgets = widgets_of();
    REQUIRE(widgets.size() == 3);
    // tips carried real coordinates, so its disable was a trash press.
    CHECK(widgets[0]["enabled"] == false);
    // fan_stack was already unplaced, so the disable was the engine's; the key
    // goes away and the registry default decides.
    CHECK_FALSE(widgets[1].contains("enabled"));
    CHECK(widgets[2]["enabled"] == true);
    // Array order drives placement order and must not change.
    CHECK(widgets[0]["id"] == "tips");
    CHECK(widgets[1]["id"] == "fan_stack");
    CHECK(widgets[2]["id"] == "led");
}

TEST_CASE_METHOD(MigrationV24Fixture, "Config migration v24: handles a legacy flat array",
                 "[config][migration][24]") {
    // Configs written before the multi-page format hold a bare array, which
    // PanelWidgetConfig::load() routes down a separate branch that can decide
    // the config is pre-grid and replace it with build_defaults(), discarding
    // every deliberate hide. The migration converts the array to the page shape
    // so that branch is never reached, and tags it like any other panel.
    write_and_init(
        {{"config_version", 23},
         {"active_printer_id", "default"},
         {"printers",
          {{"default",
            {{"panel_widgets",
              {{"home",
                json::array({{{"id", "tips"},
                              {"enabled", false},
                              {"col", 2},
                              {"row", 0},
                              {"colspan", 4},
                              {"rowspan", 2}},
                             {{"id", "led"}, {"enabled", true}, {"col", 3}, {"row", 2}}})}}}}}}}});

    auto homecfg = panel_of();
    REQUIRE(homecfg.is_object());
    REQUIRE(homecfg.contains("pages"));
    CHECK(homecfg["layout_units"] == "cells_v21");
    auto widgets = homecfg["pages"][0]["widgets"];
    REQUIRE(widgets.size() == 2);
    CHECK(widgets[0]["enabled"] == false); // deliberate hide survives
    CHECK(widgets[0]["col"] == 2);         // and so does its position
    CHECK(widgets[0]["colspan"] == 4);
}

TEST_CASE_METHOD(MigrationV24Fixture,
                 "Config migration v24: carries the cached row count onto the panel",
                 "[config][migration][24]") {
    // /ui/cached_grid/<panel>/rows is a row count in cells of the old grid. It
    // is the one thing about that grid a saved layout cannot re-derive on its
    // own — the old row axis was sized from the widgets in use, with this as a
    // floor for widgets whose hardware gate had not yet fired. So it moves onto
    // the panel beside the tag rather than being dropped, and /ui loses the key.
    write_and_init({{"config_version", 23},
                    {"ui", {{"cached_grid", {{"home", {{"rows", 4}}}}}}},
                    {"active_printer_id", "default"},
                    {"printers",
                     {{"default",
                       {{"panel_widgets",
                         {{"home", home({{{"id", "led"},
                                          {"enabled", true},
                                          {"col", 1},
                                          {"row", 1},
                                          {"colspan", 1},
                                          {"rowspan", 1}}})}}}}}}}});

    auto ui = config.get<json>("/ui", json());
    CHECK_FALSE(ui.contains("cached_grid"));
    CHECK(panel_of()["legacy_rows"] == 4);
}
