// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/plugin_host_test_support.h"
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

} // namespace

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

#endif // HELIX_HAS_PLUGINS
