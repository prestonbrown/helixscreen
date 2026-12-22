// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "helix-xml/src/xml/lv_xml_translation.h"
#include "plugin_host.h"
#include "plugin_menu.h"
#include "scope_exit.h"

#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;
namespace pm = helix::plugin_menu;

namespace {

/// A loadable plugin named `id` with the given menu_items JSON array body and main.lua.
void write_menu_plugin(const std::filesystem::path& root, const std::string& id,
                       const std::string& name, const std::string& items, const std::string& lua,
                       const std::string& extra = "") {
    std::filesystem::create_directories(root / id);
    std::ofstream(root / id / "manifest.json")
        << R"({"id":")" << id << R"(","name":")" << name << R"(","version":"1.0.0",)" << extra
        << R"("menu_items":[)" << items << "]}";
    std::ofstream(root / id / "main.lua") << lua;
}

std::string spool_item(const std::string& id, const std::string& extra = "") {
    return R"({"id":")" + id + R"(","menu":"spool","label":"Item )" + id + R"(","handler":"run")" +
           extra + "}";
}

std::vector<std::string> item_ids(const std::vector<pm::Entry>& entries) {
    std::vector<std::string> out;
    for (const auto& e : entries)
        out.push_back(e.plugin_id + "/" + e.item_id);
    return out;
}

constexpr const char* kRunLua = R"(helix.ui.on("run", function(ctx) end))";

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "declared items resolve with labels in load order",
                 "[plugin][menu]") {
    TempDir tmp;
    write_menu_plugin(tmp.path, "b-plug", "Bee", spool_item("x"), kRunLua);
    write_menu_plugin(tmp.path, "a-plug", "Ay",
                      spool_item("one", R"(,"icon":"tune")") + "," + spool_item("two"), kRunLua);
    HostRig rig(enabled_all({{"a-plug", {}}, {"b-plug", {}}}));
    CHECK_FALSE(pm::any_declared(pm::MenuKind::Spool));
    rig.host->load_from(tmp.path.string());
    CHECK(pm::any_declared(pm::MenuKind::Spool));
    CHECK(pm::any_declared(pm::MenuKind::Spool, "a-plug"));
    CHECK_FALSE(pm::any_declared(pm::MenuKind::Spool, "c-plug"));
    CHECK_FALSE(pm::any_declared(pm::MenuKind::PrintFile));
    CHECK_FALSE(pm::any_declared(pm::MenuKind::Tile));

    auto entries = pm::resolve(pm::MenuKind::Spool, json::object());
    CHECK(item_ids(entries) == std::vector<std::string>{"a-plug/one", "a-plug/two", "b-plug/x"});
    REQUIRE(entries.size() == 3);
    CHECK(entries[0].plugin_name == "Ay");
    CHECK(entries[0].label == "Item one");
    CHECK(entries[0].icon == "tune");
    CHECK(entries[0].enabled);
    CHECK(entries[0].reason.empty());
    CHECK(entries[0].gen != 0);
    CHECK(entries[2].plugin_name == "Bee");
    CHECK(entries[1].icon.empty());

    CHECK(pm::resolve(pm::MenuKind::PrintFile, json::object()).empty());
    CHECK(item_ids(pm::resolve(pm::MenuKind::Spool, json::object(), "b-plug")) ==
          std::vector<std::string>{"b-plug/x"});
}

TEST_CASE_METHOD(LVGLTestFixture, "a menu item's plugin heading is translated like its label",
                 "[plugin][menu][i18n]") {
    helix::ScopeExit restore([] { lv_translation_set_language("en"); });
    TempDir tmp;
    write_menu_plugin(tmp.path, "tr-plug", "Heading Name", spool_item("one"), kRunLua);
    std::filesystem::create_directories(tmp.path / "tr-plug" / "i18n");
    std::ofstream(tmp.path / "tr-plug" / "i18n" / "de.xml")
        << "<translations languages=\"de\">"
           "<translation tag=\"Heading Name\" de=\"Kopfname\"/>"
           "<translation tag=\"Item one\" de=\"Eintrag eins\"/>"
           "</translations>";
    HostRig rig(enabled_all({{"tr-plug", {}}}));
    rig.host->load_from(tmp.path.string());
    lv_translation_set_language("de");

    auto entries = pm::resolve(pm::MenuKind::Spool, json::object());
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].label == "Eintrag eins");
    CHECK(entries[0].plugin_name == "Kopfname");
}

TEST_CASE_METHOD(LVGLTestFixture, "a check result shows, hides or disables only its own item",
                 "[plugin][menu]") {
    enum class Shows { Enabled, Disabled, Hidden };
    struct Row {
        const char* id;
        const char* check; ///< body of the check function
        Shows shows;
        bool reports; ///< logged as a bad return value
    };
    const Row rows[] = {
        {"no", "return false", Shows::Hidden, false},
        {"yes", "return true", Shows::Enabled, false},
        {"grey", R"(return {visible = true, enabled = false, reason = "Not now"})", Shows::Disabled,
         false},
        {"by-ctx", "return ctx.spool_id == 42", Shows::Enabled, false},
        {"raises", R"(error("boom"))", Shows::Hidden, false},
        {"bad", "return 1", Shows::Hidden, true},
        // Each __index would misbehave if anything read the table through it.
        {"m-error", R"(return setmetatable({}, {__index = function() error("from __index") end}))",
         Shows::Hidden, true},
        {"m-loop", "return setmetatable({}, {__index = function() while true do end end})",
         Shows::Hidden, true},
        {"m-store",
         R"(return setmetatable({}, {__index = function()
             helix.storage.set("leak", 1); return true end}))",
         Shows::Hidden, true},
        // Valid fields read raw: only the metatable rule hides this one.
        {"bare", "return setmetatable({visible = true, enabled = true}, {})", Shows::Hidden, true},
        // A reason that is a table is refused by type, never converted.
        {"why",
         R"(return {visible = true, enabled = false,
             reason = setmetatable({}, {__tostring = function() return "x" end})})",
         Shows::Hidden, true},
    };
    TempDir tmp;
    json block = json{{"enabled", json::object()}};
    for (const Row& row : rows) {
        write_menu_plugin(tmp.path, row.id, row.id,
                          spool_item("x", R"(,"check":")" + std::string(row.id) + R"(")") + "," +
                              spool_item("fine"),
                          std::string(R"(helix.ui.on("run", function() end)
                              helix.ui.on("probe", function() probe = helix.storage.get("leak") end)
                              helix.ui.on(")") +
                              row.id + R"(", function(ctx) )" + row.check + " end)",
                          R"("permissions":["storage"],)");
        block["enabled"][row.id] = {{"version", "1.0.0"}, {"permissions", {"storage"}}};
    }
    HostRig rig(block);
    rig.host->load_from(tmp.path.string());
    helix::LogCapture logs;
    for (const Row& row : rows) {
        INFO(row.id);
        const std::string id = row.id;
        const auto entries = pm::resolve(pm::MenuKind::Spool, json{{"spool_id", 42}}, id);
        std::vector<std::string> expected{id + "/fine"};
        if (row.shows != Shows::Hidden)
            expected.insert(expected.begin(), id + "/x");
        CHECK(item_ids(entries) == expected);
        if (row.shows != Shows::Hidden && !entries.empty()) {
            CHECK(entries[0].enabled == (row.shows == Shows::Enabled));
            CHECK(entries[0].reason == (row.shows == Shows::Disabled ? "Not now" : ""));
        }
        CHECK(logs.count_containing("menu check '" + id + "' must return a boolean") ==
              (row.reports ? 1 : 0));

        LuaRuntime* rt = rig.host->runtime(id);
        REQUIRE(rt);
        CHECK_FALSE(rt->faulted());
        CHECK(dispatch_ui_handler(*rt, "probe", std::nullopt));
        lua_getglobal(rt->state(), "probe");
        CHECK(lua_isnil(rt->state(), -1));
        lua_pop(rt->state(), 1);
    }
    CHECK(logs.count_containing("boom") == 1);
    CHECK(logs.count_containing("from __index") == 0);
    // The context reaches the check.
    CHECK(item_ids(pm::resolve(pm::MenuKind::Spool, json{{"spool_id", 7}}, "by-ctx")) ==
          std::vector<std::string>{"by-ctx/fine"});
    drain();
    REQUIRE(rig.info("raises"));
    CHECK(rig.info("raises")->status == PluginStatus::Loaded);
}

TEST_CASE_METHOD(LVGLTestFixture, "faulted runtime contributes nothing", "[plugin][menu]") {
    TempDir tmp;
    write_menu_plugin(tmp.path, "a-plug", "Ay", spool_item("x"), R"(
        runs = 0
        helix.ui.on("run", function() runs = runs + 1 end)
        helix.ui.on("spin", function() while true do end end)
    )");
    HostRig rig(enabled("a-plug", {}));
    rig.host->load_from(tmp.path.string());
    auto before = pm::resolve(pm::MenuKind::Spool, json::object());
    REQUIRE(before.size() == 1);
    // Faulted but not yet unloaded: the unload is deferred to the main loop.
    dispatch_ui_handler(*rig.host->runtime("a-plug"), "spin", std::nullopt);
    LuaRuntime* rt = rig.host->runtime("a-plug");
    REQUIRE(rt);
    REQUIRE(rt->faulted());
    CHECK(pm::resolve(pm::MenuKind::Spool, json::object()).empty());
    CHECK_FALSE(pm::any_declared(pm::MenuKind::Spool));
    pm::activate(before[0], json::object());
    lua_State* L = rt->state();
    lua_getglobal(L, "runs");
    CHECK(lua_tointeger(L, -1) == 0);
    lua_pop(L, 1);
    drain();
    CHECK(rig.host->runtime("a-plug") == nullptr);
    pm::activate(before[0], json::object());
}

TEST_CASE_METHOD(LVGLTestFixture, "a disabled plugin lists nothing and a stale row runs nothing",
                 "[plugin][menu]") {
    TempDir tmp;
    write_menu_plugin(tmp.path, "a-plug", "Ay", spool_item("x"), R"(
        runs = 0
        helix.ui.on("run", function() runs = runs + 1 end)
    )");
    HostRig rig(enabled("a-plug", {}));
    rig.host->load_from(tmp.path.string());
    auto entries = pm::resolve(pm::MenuKind::Spool, json::object());
    REQUIRE(entries.size() == 1);
    rig.host->disable("a-plug");
    CHECK(pm::resolve(pm::MenuKind::Spool, json::object()).empty());
    CHECK_FALSE(pm::any_declared(pm::MenuKind::Spool));
    pm::activate(entries[0], json::object()); // nothing loaded: no-op
    REQUIRE(rig.host->enable("a-plug"));
    pm::activate(entries[0], json::object()); // a newer load of the same id
    lua_State* L = rig.host->runtime("a-plug")->state();
    lua_getglobal(L, "runs");
    CHECK(lua_tointeger(L, -1) == 0);
    lua_pop(L, 1);
    auto fresh = pm::resolve(pm::MenuKind::Spool, json::object());
    REQUIRE(fresh.size() == 1);
    pm::activate(fresh[0], json::object());
    lua_getglobal(L, "runs");
    CHECK(lua_tointeger(L, -1) == 1);
    lua_pop(L, 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "each menu's row cap applies across plugins", "[plugin][menu]") {
    struct Row {
        pm::MenuKind kind;
        const char* menu;
        int per_plugin;
        int cap;
    };
    const Row rows[] = {
        {pm::MenuKind::Spool, "spool", 3, 6},
        {pm::MenuKind::FilamentSlot, "filament_slot", 6, 16},
    };
    for (const Row& row : rows) {
        INFO(row.menu);
        REQUIRE(pm::row_cap(row.kind) == row.cap);
        std::string items;
        for (int i = 0; i < row.per_plugin; ++i)
            items += std::string(i ? "," : "") + R"({"id":"i)" + std::to_string(i) +
                     R"(","menu":")" + row.menu + R"(","label":"L","handler":"run"})";
        TempDir tmp;
        for (const char* id : {"a-plug", "b-plug", "c-plug"})
            write_menu_plugin(tmp.path, id, id, items, kRunLua);
        HostRig rig(enabled_all({{"a-plug", {}}, {"b-plug", {}}, {"c-plug", {}}}));
        rig.host->load_from(tmp.path.string());

        std::vector<std::string> expected;
        for (int i = 0; i < row.cap; ++i)
            expected.push_back(std::string(1, static_cast<char>('a' + i / row.per_plugin)) +
                               "-plug/i" + std::to_string(i % row.per_plugin));
        CHECK(item_ids(pm::resolve(row.kind, json::object())) == expected);
    }
}

TEST_CASE("menu calls without a host are empty", "[plugin][menu]") {
    REQUIRE(PluginHost::live() == nullptr);
    CHECK_FALSE(pm::any_declared(pm::MenuKind::Spool));
    CHECK(pm::resolve(pm::MenuKind::Spool, json::object()).empty());
    pm::activate(pm::Entry{"a-plug", "Ay", "x", "X", "", "", true, 1}, json::object());
    CHECK(pm::row_cap(pm::MenuKind::PrintFile) == 8);
    CHECK(pm::row_cap(pm::MenuKind::Tile) == 4);
}

#endif // HELIX_HAS_PLUGINS
