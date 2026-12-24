// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../test_fixtures.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "../test_helpers/plugin_test_support.h"
#include "lua_panel_widget.h"
#include "plugin_host.h"

#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {

/// A plugin `id` declaring widget `<id>__tile`, with `items` as its menu_items body.
void write_tile_plugin(const std::filesystem::path& root, const std::string& id,
                       const std::string& items) {
    std::filesystem::create_directories(root / id / "ui");
    std::ofstream(root / id / "manifest.json") << R"({"id":")" << id << R"(","name":")" << id
                                               << R"(","version":"1.0.0","widgets":[{"id":")" << id
                                               << R"(__tile","name":"Tile","component":")" << id
                                               << R"(__tile"}],"menu_items":[)" << items << "]}";
    std::ofstream(root / id / "ui" / (id + "__tile.xml"))
        << R"(<component><view extends="lv_obj" width="100%" height="100%"/></component>)";
    std::ofstream(root / id / "main.lua")
        << R"(helix.ui.on("go", function(ctx) seen_widget = ctx.widget end))";
}

std::unique_ptr<LuaPanelWidget> tile_widget(PluginHost& host, const std::string& id) {
    return std::make_unique<LuaPanelWidget>(id + "__tile", id, id + "__tile",
                                            host.runtime(id)->token());
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a plugin tile's gear follows its tile menu items",
                 "[plugin][lua_bindings_widget][menu]") {
    TempDir tmp;
    write_tile_plugin(tmp.path, "with-items",
                      R"({"id":"t","menu":"tile","label":"Tile thing","handler":"go"})");
    write_tile_plugin(tmp.path, "no-items",
                      R"({"id":"f","menu":"print_file","label":"File thing","handler":"go"})");
    HostRig rig(enabled_all({{"with-items", {}}, {"no-items", {}}}));
    rig.host->load_from(tmp.path.string());

    CHECK(tile_widget(*rig.host, "with-items")->has_edit_configure());
    CHECK_FALSE(tile_widget(*rig.host, "no-items")->has_edit_configure());

    auto w = tile_widget(*rig.host, "with-items");
    rig.host->disable("with-items");
    CHECK_FALSE(w->has_edit_configure());
}

TEST_CASE_METHOD(XMLTestFixture, "a plugin tile's gear opens only that plugin's tile items",
                 "[plugin][lua_bindings_widget][menu]") {
    REQUIRE(register_component("plugin_items_menu"));
    TempDir tmp;
    write_tile_plugin(tmp.path, "mine",
                      R"({"id":"t","menu":"tile","label":"Mine thing","handler":"go"})");
    write_tile_plugin(tmp.path, "other",
                      R"({"id":"t","menu":"tile","label":"Other thing","handler":"go"})");
    HostRig rig(enabled_all({{"mine", {}}, {"other", {}}}));
    rig.host->load_from(tmp.path.string());

    auto w = tile_widget(*rig.host, "mine");
    lv_obj_t* root = lv_obj_create(test_screen());
    w->attach_tile(root, test_screen());
    CHECK_FALSE(w->on_edit_configure());

    lv_obj_t* rows = lv_obj_find_by_name(test_screen(), "plugin_rows");
    REQUIRE(rows);
    lv_obj_t* label = lv_obj_find_by_name(rows, "item_label");
    REQUIRE(label);
    CHECK(std::string(lv_label_get_text(label)) == "Mine thing");
    uint32_t items = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(rows); ++i)
        items += lv_obj_find_by_name(lv_obj_get_child(rows, static_cast<int32_t>(i)),
                                     "item_label") != nullptr;
    CHECK(items == 1);

    lv_obj_send_event(lv_obj_get_parent(lv_obj_get_parent(label)), LV_EVENT_CLICKED, nullptr);
    lua_State* L = rig.host->runtime("mine")->state();
    lua_getglobal(L, "seen_widget");
    CHECK(std::string(lua_tostring(L, -1)) == "tile");
    lua_pop(L, 1);
    w->detach_tile();
    process_lvgl(20);
}

#endif // HELIX_HAS_PLUGINS
