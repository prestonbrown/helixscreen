// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../test_helpers/log_capture.h"
#include "../test_helpers/plugin_test_support.h"
#include "core/update_queue.h"
#include "lua_include.h"
#include "lua_runtime.h"

#include <chrono>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using helix::plugin::test::TestRuntime;

TEST_CASE("sandbox removes host access", "[plugin][lua_runtime]") {
    TestRuntime t;
    REQUIRE(t.run(R"(
        io_t, os_t, pkg_t, dbg_t = type(io), type(os), type(package), type(debug)
        dofile_t, loadfile_t, dump_t = type(dofile), type(loadfile), type(string.dump)
        local f, err = load("\27Lua", "bin")
        binary_rejected = (f == nil and err:find("binary") ~= nil)
        text_ok = load("return 5")() == 5
        env_ok = load("return y", "c", "t", { y = 9 })() == 9
        count_ok = type(collectgarbage("count")) == "number"
        stop_ok = pcall(collectgarbage, "stop")
    )"));
    for (const char* g : {"io_t", "os_t", "pkg_t", "dbg_t", "dofile_t", "loadfile_t", "dump_t"})
        CHECK(t.global(g) == "nil");
    CHECK(t.global("binary_rejected") == "true");
    CHECK(t.global("text_ok") == "true");
    CHECK(t.global("env_ok") == "true");
    CHECK(t.global("count_ok") == "true");
    CHECK(t.global("stop_ok") == "false");
}

TEST_CASE("require resolves inside the plugin and caches", "[plugin][lua_runtime]") {
    TestRuntime t;
    REQUIRE(t.run(R"(
        a = require("util").answer
        d1 = require("deep"); d2 = require("deep")
        same = (d1 == d2)
    )"));
    CHECK(t.global("a") == "42");
    CHECK(t.global("same") == "true");
    CHECK(t.global("loads") == "1");
    CHECK_FALSE(t.run(R"(require("missing"))"));
}

TEST_CASE("require names that escape the plugin are refused", "[plugin][lua_runtime]") {
    CHECK(require_candidates("/p", "../x").empty());
    CHECK(require_candidates("/p", "/etc/passwd").empty());
    CHECK(require_candidates("/p", "a..b").empty());
    CHECK(require_candidates("/p", ".a").empty());
    CHECK(require_candidates("/p", "a.").empty());
    CHECK(require_candidates("/p", "").empty());
    CHECK(require_candidates("/p", "a.b") ==
          std::vector<std::string>{"/p/a/b.lua", "/p/lib/a/b.lua"});
}

TEST_CASE("error window slides", "[plugin][lua_runtime]") {
    ErrorWindow w(3, std::chrono::seconds(60));
    auto t0 = ErrorWindow::Clock::time_point{};
    CHECK_FALSE(w.record(t0));
    CHECK_FALSE(w.record(t0 + std::chrono::seconds(30)));
    CHECK_FALSE(w.record(t0 + std::chrono::seconds(61)));
    CHECK(w.record(t0 + std::chrono::seconds(62)));
}

TEST_CASE("source larger than the memory cap is refused", "[plugin][lua_runtime]") {
    LuaRuntime::Limits limits;
    limits.memory_bytes = 256 * 1024;
    TestRuntime t(limits);
    std::string ones;
    ones.reserve(1000000);
    for (int i = 0; i < 500000; ++i)
        ones += "1,";
    std::string chunk = "local t = {" + ones + "}";
    CHECK(chunk.size() > limits.memory_bytes);
    CHECK_FALSE(t.run(chunk));
    CHECK(t.rt->faulted());
    CHECK(t.fault.find("memory") != std::string::npos);
    CHECK(t.rt->memory_used() <= 256 * 1024);
}

TEST_CASE("a script that never ends is stopped and faults the plugin",
          "[plugin][lua_runtime][lua_budget]") {
    struct Row {
        const char* name;
        const char* lua;
        std::chrono::seconds limit;
    };
    using std::chrono::seconds;
    const Row rows[] = {
        {"a loop", "while true do end", seconds(2)},
        {"pcall cannot swallow the kill",
         "while true do pcall(function() while true do end end) end", seconds(2)},
        // Over a billion match steps inside string.find, a C function the count hook never
        // interrupts; the limit leaves room for a loaded machine.
        {"a backtracking string pattern",
         R"(for _ = 1, 4 do pcall(string.find, ("a"):rep(2000), "^.-.-.-x") end)", seconds(4)},
        {"swallowed by coroutine.resume",
         "local co = coroutine.create(function() while true do end end); ok = "
         "coroutine.resume(co)",
         seconds(2)},
        {"followed by a yield",
         "local co = coroutine.create(function() while true do end end); ok = "
         "coroutine.resume(co); coroutine.yield()",
         seconds(2)},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        TestRuntime t;
        const auto start = std::chrono::steady_clock::now();
        CHECK_FALSE(t.run(row.lua));
        CHECK(std::chrono::steady_clock::now() - start < row.limit);
        CHECK(t.rt->faulted());
        CHECK(t.fault.find("time budget") != std::string::npos);
    }
}

TEST_CASE("string.rep of an empty string returns at once however large the count",
          "[plugin][lua_runtime][lua_budget]") {
    // Unguarded, each call loops ten billion times inside C, where the budget never
    // looks, so the loop takes tens of seconds.
    TestRuntime t;
    auto start = std::chrono::steady_clock::now();
    REQUIRE(t.run(R"(
        a = string.rep("", 1e10)
        b = (""):rep(1e10, "")
        c = string.rep("ab", 3, ",")
        d = string.rep("", 3, "-")
        ok, err = pcall(string.rep, "", 2.5)
    )"));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
    CHECK(t.global("a") == "");
    CHECK(t.global("b") == "");
    CHECK(t.global("c") == "ab,ab,ab");
    CHECK(t.global("d") == "--");
    CHECK(t.global("ok") == "false"); // a non-integer count is still refused
    CHECK_FALSE(t.rt->faulted());
}

namespace {
// helix.test_wait() suspends and hands its Pending to the test.
void install_test_wait(LuaRuntime& rt, std::vector<LuaRuntime::Pending>* sink) {
    lua_State* L = rt.state();
    lua_getglobal(L, "helix");
    lua_pushlightuserdata(L, sink);
    lua_pushcclosure(
        L,
        [](lua_State* co) -> int {
            auto* s = static_cast<std::vector<LuaRuntime::Pending>*>(
                lua_touserdata(co, lua_upvalueindex(1)));
            return LuaRuntime::from(co).await_async(
                co, [s](LuaRuntime::Pending p) { s->push_back(p); });
        },
        1);
    lua_setfield(L, -2, "test_wait");
    lua_pop(L, 1);
}

LuaRuntime::PushFn push_int(lua_Integer v) {
    return [v](lua_State* co) {
        lua_pushinteger(co, v);
        return 1;
    };
}

// helix.test_ref_many(f, n) takes n registry refs to f; the registry keeps every entry,
// so the held memory grows with n.
void install_test_ref_many(LuaRuntime& rt) {
    lua_State* L = rt.state();
    lua_getglobal(L, "helix");
    lua_pushcfunction(L, [](lua_State* co) -> int {
        auto& rt = LuaRuntime::from(co);
        int n = luaL_checkinteger(co, 2);
        for (int i = 0; i < n; ++i)
            rt.ref_value(co, 1);
        return 0;
    });
    lua_setfield(L, -2, "test_ref_many");
    lua_pop(L, 1);
}
} // namespace

TEST_CASE("a reply after the runtime is gone is dropped", "[plugin][lua_runtime][async]") {
    std::vector<LuaRuntime::Pending> pending;
    {
        TestRuntime t;
        install_test_wait(*t.rt, &pending);
        REQUIRE(t.run("helix.test_wait()"));
    }
    REQUIRE(pending.size() == 1);
    pending[0].resolve(push_int(1));
    helix::ui::UpdateQueue::instance().drain();
    SUCCEED(); // ASAN is what proves nothing touched the destroyed runtime
}

TEST_CASE("nested entries stop at the depth cap", "[plugin][lua_runtime][async]") {
    TestRuntime t;
    // helix.reenter(f) runs f as a new entry synchronously, the way a subject observer does.
    lua_State* L = t.rt->state();
    lua_getglobal(L, "helix");
    lua_pushcfunction(L, [](lua_State* co) -> int {
        auto& rt = LuaRuntime::from(co);
        int ref = rt.ref_value(co, 1);
        rt.invoke(ref);
        rt.unref(ref);
        return 0;
    });
    lua_setfield(L, -2, "reenter");
    lua_pop(L, 1);

    t.run(R"(
        depth = 0
        local function recurse() depth = depth + 1; helix.reenter(recurse) end
        recurse()
    )");
    CHECK(t.global("depth") == "8");
}

TEST_CASE("registering callbacks at the memory cap faults instead of aborting",
          "[plugin][lua_runtime][async]") {
    LuaRuntime::Limits limits;
    limits.memory_bytes = 256 * 1024;
    TestRuntime t(limits);
    install_test_ref_many(*t.rt);
    CHECK_FALSE(t.run("helix.test_ref_many(function() end, 200000); "
                      "local t = {} for i = 1, 1000 do t[i] = {} end"));
    CHECK(t.rt->faulted());
    CHECK(t.fault.find("memory") != std::string::npos);
}

TEST_CASE("an async result larger than the cap faults the plugin", "[plugin][lua_runtime][async]") {
    LuaRuntime::Limits limits;
    limits.memory_bytes = 256 * 1024;
    TestRuntime t(limits);
    std::vector<LuaRuntime::Pending> pending;
    install_test_wait(*t.rt, &pending);
    // Both globals exist before the wait, so the resumed entry performs no allocation
    // and only the explicit post-push check can fault it.
    REQUIRE(t.run("got = false; after = false"));
    REQUIRE(t.run("got = helix.test_wait(); after = true"));
    pending[0].resolve([](lua_State* co) {
        std::string big(1 << 20, 'x');
        lua_pushlstring(co, big.data(), big.size());
        return 1;
    });
    helix::ui::UpdateQueue::instance().drain();
    CHECK(t.rt->faulted());
    CHECK(t.fault.find("memory") != std::string::npos);
    CHECK(t.global("after") == "false"); // the entry never resumed past the wait
}

TEST_CASE("plugin-relative paths stay inside the plugin", "[plugin][lua_runtime]") {
    CHECK(is_plugin_relative_path("main.lua"));
    CHECK(is_plugin_relative_path("lib/util.lua"));
    CHECK_FALSE(is_plugin_relative_path(""));
    CHECK_FALSE(is_plugin_relative_path("/etc/x.lua"));
    CHECK_FALSE(is_plugin_relative_path("../x.lua"));
    CHECK_FALSE(is_plugin_relative_path("lib/../../x.lua"));
    CHECK_FALSE(is_plugin_relative_path("lib//x.lua"));
    CHECK_FALSE(is_plugin_relative_path("./x.lua"));
    CHECK_FALSE(is_plugin_relative_path("main.txt"));
    CHECK_FALSE(is_plugin_relative_path("a b.lua"));
    CHECK_FALSE(is_plugin_relative_path(std::string(125, 'a') + ".lua"));
}

namespace {
/// Registry ref of the global function `name`.
int global_ref(TestRuntime& t, const char* name) {
    lua_State* L = t.rt->state();
    lua_getglobal(L, name);
    int ref = t.rt->ref_value(L, -1);
    lua_pop(L, 1);
    return ref;
}

} // namespace

TEST_CASE("call_sync refuses a faulted runtime and a nested call", "[plugin][lua_runtime][check]") {
    TestRuntime t;
    lua_State* L = t.rt->state();
    REQUIRE(t.run("function f() return true end"));
    int ref = global_ref(t, "f");
    // A binding that runs a check from inside an entry.
    lua_pushinteger(L, ref);
    lua_pushcclosure(
        L,
        [](lua_State* co) -> int {
            auto& rt = LuaRuntime::from(co);
            lua_pushboolean(
                co, rt.call_sync(static_cast<int>(lua_tointeger(co, lua_upvalueindex(1))), {}, {}));
            return 1;
        },
        1);
    lua_setglobal(L, "nested");
    helix::LogCapture logs;
    REQUIRE(t.run("nested_ok = nested()"));
    CHECK(t.global("nested_ok") == "false");
    CHECK(logs.count_containing("cannot run inside another plugin entry") == 1);

    t.run("while true do end");
    REQUIRE(t.rt->faulted());
    bool read = false;
    CHECK_FALSE(t.rt->call_sync(ref, {}, [&read](lua_State*, int) { read = true; }));
    CHECK_FALSE(read);
}

TEST_CASE("a <close> handler runs inside its entry, contained",
          "[plugin][lua_runtime][lua_budget]") {
    // Each handler runs as the entry ends, after an error or a stray yield.
    struct Row {
        const char* name;
        const char* handler;
        const char* end;
        bool faults; // an overrun faults, as any entry's does
    };
    const Row rows[] = {
        {"raises", R"(error("from close"))", "local _ = nil + 1", false},
        {"loops", "while true do end", "local _ = nil + 1", true},
        {"loops after a yield", "while true do end", "coroutine.yield()", true},
        {"grows past the memory cap", R"(big = string.rep("x", 8 * 1024 * 1024))",
         "coroutine.yield()", false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        TestRuntime t;
        const auto start = std::chrono::steady_clock::now();
        CHECK_FALSE(t.run(std::string("local g <close> = setmetatable({}, {__close = function() ") +
                          row.handler + " end})\n" + row.end));
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
        CHECK(t.rt->faulted() == row.faults);
        CHECK(t.global("big") == "nil");
        CHECK(t.rt->memory_used() <= t.rt->memory_cap());
        if (!row.faults) {
            CHECK(t.run("after = true"));
        }
    }
}

TEST_CASE("plugins cannot have __gc finalizers", "[plugin][lua_runtime]") {
    TestRuntime t;
    // Lua 5.4 marks an object for finalization only when setmetatable sees __gc, so one added
    // later never runs.
    REQUIRE(t.run(R"(
        ok, err = pcall(setmetatable, {}, {__gc = function() while true do end end})
        plain = getmetatable(setmetatable({}, {__index = {a = 1}})) ~= nil
        local mt = {}
        local obj = setmetatable({}, mt)
        mt.__gc = function() ran = true end
        obj = nil
        collectgarbage()
        collectgarbage()
    )"));
    CHECK(t.global("ok") == "false");
    CHECK(t.global("err").find("__gc is not available to plugins") != std::string::npos);
    CHECK(t.global("plain") == "true");
    CHECK(t.global("ran") == "nil");
}

// Only a C++ build of Lua runs this destructor; a C build longjmps past it.
TEST_CASE("a Lua error unwinds C++ destructors in a C function", "[lua]") {
    static int destroyed = 0;
    struct Probe {
        ~Probe() {
            ++destroyed;
        }
    };
    destroyed = 0;

    lua_State* L = luaL_newstate();
    lua_pushcfunction(L, [](lua_State* s) -> int {
        Probe p;
        return luaL_error(s, "raised");
    });
    CHECK(lua_pcall(L, 0, 0, 0) == LUA_ERRRUN);
    CHECK(destroyed == 1);
    lua_close(L);
}

#endif // HELIX_HAS_PLUGINS
