// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/scoped_single_instance_def.h"
#include "config.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("find_widget_def resolves multi-instance IDs", "[panel_widget][multi_instance]") {
    ScopedSingleInstanceDef single("shutdown");
    const struct {
        const char* id;
        const char* def; // nullptr: resolves to nothing
    } rows[] = {
        {"shutdown", "shutdown"},
        {"shutdown:1", nullptr},
        {"shutdown:42", nullptr},
        {"nonexistent", nullptr},
        {"nonexistent:1", nullptr},
        {"power:", nullptr},
        {"power:abc", nullptr},
        {"favorite_macro", "favorite_macro"},
        {"favorite_macro:1", "favorite_macro"},
    };
    for (const auto& r : rows) {
        INFO(r.id);
        const auto* def = find_widget_def(r.id);
        REQUIRE((def != nullptr) == (r.def != nullptr));
        if (def) {
            CHECK(std::string(def->id) == r.def);
        }
    }
    CHECK(find_widget_def("favorite_macro")->multi_instance);
}

TEST_CASE("WidgetFactory receives instance ID", "[panel_widget][multi_instance]") {
    init_widget_registrations();

    const auto* def = find_widget_def("favorite_macro");
    REQUIRE(def != nullptr);
    REQUIRE(def->multi_instance == true);
    REQUIRE(def->factory != nullptr);

    auto widget = def->factory("favorite_macro:7");
    REQUIRE(widget != nullptr);
    REQUIRE(std::string(widget->id()) == "favorite_macro:7");
}

namespace {

/// A saved home-layout entry; a disabled one has no cell.
json widget(const char* id, bool enabled = true, int col = 0, int span = 1) {
    return {{"id", id},
            {"enabled", enabled},
            {"col", enabled ? col : -1},
            {"row", enabled ? 0 : -1},
            {"colspan", span},
            {"rowspan", span}};
}

const PanelWidgetEntry* find_entry(const PanelWidgetConfig& pwc, const std::string& id) {
    for (const auto& e : pwc.entries()) {
        if (e.id == id)
            return &e;
    }
    return nullptr;
}

} // namespace

namespace helix {
class MultiInstanceMigrationFixture {
  protected:
    Config config;

    void setup_with_widgets(const json& widgets_json, const std::string& panel_id = "home") {
        ConfigTestAccess::data(config) = json::object();
        ConfigTestAccess::data(config)["printers"]["default"]["panel_widgets"][panel_id] =
            widgets_json;
    }
};
} // namespace helix

TEST_CASE_METHOD(helix::MultiInstanceMigrationFixture,
                 "Config migration: favorite_macro_N to favorite_macro:N",
                 "[panel_widget][multi_instance]") {
    json first = widget("favorite_macro_1");
    first["config"] = {{"macro_name", "CLEAN_NOZZLE"}};
    json third = widget("favorite_macro_3", false);
    third["config"] = {{"macro_name", "HOME_ALL"}};
    setup_with_widgets({first, third});

    PanelWidgetConfig pwc("home", config);
    pwc.load();

    REQUIRE(find_entry(pwc, "favorite_macro_1") == nullptr);
    REQUIRE(find_entry(pwc, "favorite_macro_3") == nullptr);

    const auto* e1 = find_entry(pwc, "favorite_macro:1");
    REQUIRE(e1 != nullptr);
    REQUIRE(e1->enabled == true);
    REQUIRE(e1->config.value("macro_name", "") == "CLEAN_NOZZLE");

    const auto* e3 = find_entry(pwc, "favorite_macro:3");
    REQUIRE(e3 != nullptr);
    REQUIRE(e3->enabled == false);
    REQUIRE(e3->config.value("macro_name", "") == "HOME_ALL");
}

TEST_CASE_METHOD(helix::MultiInstanceMigrationFixture,
                 "mint_instance_id generates monotonically increasing IDs",
                 "[panel_widget][multi_instance]") {
    const struct {
        std::vector<const char*> existing;
        const char* minted;
    } rows[] = {
        {{"shutdown"}, "favorite_macro:1"},
        {{"favorite_macro:1"}, "favorite_macro:2"},
        {{"favorite_macro:1", "favorite_macro:5"}, "favorite_macro:6"}, // a gap is not reused
    };
    for (const auto& r : rows) {
        INFO(r.minted);
        json widgets = json::array();
        for (size_t i = 0; i < r.existing.size(); ++i) {
            widgets.push_back(widget(r.existing[i], true, static_cast<int>(i)));
        }
        setup_with_widgets(widgets);
        PanelWidgetConfig pwc("home", config);
        pwc.load();

        CHECK(pwc.mint_instance_id("favorite_macro") == r.minted);
    }
}

TEST_CASE_METHOD(helix::MultiInstanceMigrationFixture,
                 "the catalog places a removed first copy again, with its settings",
                 "[panel_widget][multi_instance]") {
    setup_with_widgets({widget("clock", false, 0, 2)});
    PanelWidgetConfig pwc("home", config);
    pwc.load();
    pwc.set_widget_config("clock", json{{"face", "analog"}});

    const std::string id = pwc.next_placeable_id("clock");
    CHECK(id == "clock");
    CHECK(pwc.get_widget_config(id).value("face", "") == "analog");
}

TEST_CASE_METHOD(helix::MultiInstanceMigrationFixture,
                 "a widget is on the grid while any copy of it is",
                 "[panel_widget][multi_instance]") {
    setup_with_widgets({widget("notifications", false), widget("notifications:2")});
    PanelWidgetConfig pwc("home", config);
    pwc.load();

    CHECK(pwc.is_any_copy_placed("notifications"));
    CHECK_FALSE(pwc.is_any_copy_placed("network"));
}

TEST_CASE_METHOD(helix::MultiInstanceMigrationFixture, "delete_entry removes entry entirely",
                 "[panel_widget][multi_instance]") {
    setup_with_widgets({widget("favorite_macro:1"), widget("favorite_macro:2", true, 1),
                        widget("shutdown", true, 2)});
    PanelWidgetConfig pwc("home", config);
    pwc.load();
    REQUIRE(find_entry(pwc, "favorite_macro:1") != nullptr);

    pwc.delete_entry("favorite_macro:1");

    CHECK(find_entry(pwc, "favorite_macro:1") == nullptr);
    CHECK(find_entry(pwc, "favorite_macro:2") != nullptr);
    CHECK(find_entry(pwc, "shutdown") != nullptr);
}
