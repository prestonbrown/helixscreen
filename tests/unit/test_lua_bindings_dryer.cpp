// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/plugin_test_support.h"
#include "lua_bindings.h"
#include "standalone_dryer.h"
#include "utf8_validation.h"

#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;
namespace sd = helix::standalone_dryer;

namespace {

/// A sink that records what the binding hands it and validates like the registry does.
class FakeSink final : public sd::IStandaloneDryerSink {
  public:
    struct Stored {
        std::string owner;
        sd::DryerSpec spec;
        sd::DryerControl control;
    };
    std::map<std::string, Stored> dryers; ///< by dryer id
    std::vector<sd::DryerReading> readings;
    std::vector<std::string> removed_owners;
    std::vector<std::string> removed_dryers;
    bool native_answer = false;
    std::string last_native_query;

    bool handled_natively(std::string_view object) const override {
        const_cast<FakeSink*>(this)->last_native_query = std::string(object);
        return native_answer;
    }
    std::string add_dryer(const std::string& owner, sd::DryerSpec spec,
                          sd::DryerControl control) override {
        std::string why = sd::validate_spec(spec);
        if (!why.empty())
            return why;
        dryers[spec.id] = Stored{owner, spec, std::move(control)};
        return {};
    }
    std::string update_dryer(const std::string&, const std::string& id,
                             const sd::DryerReading& reading) override {
        auto it = dryers.find(id);
        if (it == dryers.end())
            return "no such dryer";
        std::string why = sd::validate_reading(it->second.spec, reading);
        if (!why.empty())
            return why;
        readings.push_back(reading);
        return {};
    }
    void remove_dryer(const std::string&, const std::string& id) override {
        removed_dryers.push_back(id);
        dryers.erase(id);
    }
    void remove_owner(const std::string& owner) override {
        removed_owners.push_back(owner);
        dryers.clear();
    }
};

/// A VDS-shaped dryer, registered into global `d`. `extra` is spliced into the spec.
std::string register_lua(const std::string& extra = "") {
    return R"(
        d = helix.dryer.register({
            id = "vds", name = "VDS Dryer",
            limits = { min_temp = 45, max_temp = 85, min_minutes = 60, max_minutes = 2880 },
            zones = { { id = "a", label = "Chamber A" }, { id = "b", label = "Chamber B" } },
            presets = { { name = "PLA", temp = 55, minutes = 480 } },
            keep_dry = { off_stops_cycle = true },
            start = function(zone, t, m) started = zone .. "/" .. t .. "/" .. m end,
            stop = function(zone) stopped = zone end,
            set_keep_dry = function(zone, on) kept = zone .. "/" .. tostring(on) end,
            )" +
           extra + R"(
        })
    )";
}

struct Rig {
    FakeSink sink;
    BoundRuntime b{{&install_dryer_bindings}};
    Rig() {
        b.backend.dryers = &sink;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "helix.dryer.register hands the sink the owner, spec and note",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    REQUIRE(r.b.t.run(register_lua()));
    REQUIRE(r.sink.dryers.count("vds") == 1);
    const auto& s = r.sink.dryers["vds"];
    CHECK(s.owner == "plugin:test-plugin");
    CHECK(s.spec.name == "VDS Dryer");
    CHECK(s.spec.source_note == "Plugin: Test Plugin");
    CHECK(s.spec.limits.min_temp_c == 45.0f);
    CHECK(s.spec.limits.max_minutes == 2880);
    REQUIRE(s.spec.zones.size() == 2);
    CHECK(s.spec.zones[1].id == "b");
    CHECK(s.spec.zones[1].label == "Chamber B");
    REQUIRE(s.spec.presets.size() == 1);
    CHECK(s.spec.presets[0].name == "PLA");
    CHECK(s.spec.supports_keep_dry);
    CHECK(s.spec.keep_dry_off_stops_cycle);
    CHECK(static_cast<bool>(s.control.set_keep_dry));
}

TEST_CASE_METHOD(LVGLTestFixture, "a long manifest name with a newline still registers",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    // 2-byte characters, so the cut has to land on a boundary, plus a control character.
    std::string name = "Dry\n";
    while (name.size() < 200)
        name += "\xC3\xA9";
    r.b.manifest.name = name;
    REQUIRE(r.b.t.run(register_lua()));
    REQUIRE(r.sink.dryers.count("vds") == 1);
    const std::string& note = r.sink.dryers["vds"].spec.source_note;
    CHECK(note.rfind("Plugin: Dry", 0) == 0);
    CHECK(note.find('\n') == std::string::npos);
    CHECK(note.size() <= sd::kMaxHintBytes);
    CHECK(helix::text_io::is_valid_utf8(note));
}

TEST_CASE_METHOD(LVGLTestFixture, "helix.dryer.register ignores a source_note from the plugin",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    CHECK_FALSE(r.b.t.run(register_lua(R"(source_note = "Official")")));
    CHECK(r.sink.dryers.empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "helix.dryer.register raises on a bad spec, naming the problem",
                 "[plugin][lua_bindings_dryer]") {
    struct Case {
        const char* what;
        std::string lua;
        const char* expect;
    };
    const Case cases[] = {
        {"unknown key", register_lua("colour = 1"), "colour"},
        {"unknown limits key", R"(helix.dryer.register({limits = {warp = 9}}))", "warp"},
        {"unknown zone key",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=1,max_temp=2,min_minutes=1,max_minutes=2},
            zones={{id="a", shape="round"}}, start=function() end, stop=function() end}))",
         "shape"},
        {"missing stop",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=40,max_temp=70,min_minutes=30,max_minutes=60},
            zones={{id="a"}}, start=function() end}))",
         "stop"},
        {"keep_dry without set_keep_dry",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=40,max_temp=70,min_minutes=30,max_minutes=60},
            zones={{id="a"}}, keep_dry={}, start=function() end, stop=function() end}))",
         "set_keep_dry"},
        {"a named key among the zones",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=40,max_temp=70,min_minutes=30,max_minutes=60},
            zones={{id="a"}, spare={id="b"}}, start=function() end, stop=function() end}))",
         "plain list"},
        {"a named key among the presets",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=40,max_temp=70,min_minutes=30,max_minutes=60},
            zones={{id="a"}}, presets={{name="PLA",temp=55,minutes=60}, extra={name="B",temp=50,minutes=60}},
            start=function() end, stop=function() end}))",
         "plain list"},
        {"a hole in the zones",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=40,max_temp=70,min_minutes=30,max_minutes=60},
            zones={{id="a"}, [3]={id="c"}}, start=function() end, stop=function() end}))",
         "plain list"},
        {"a zones entry that is not a table",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=40,max_temp=70,min_minutes=30,max_minutes=60},
            zones={"a"}, start=function() end, stop=function() end}))",
         "a zones entry must be a table"},
        {"limit above the host ceiling",
         R"(helix.dryer.register({id="x", name="X", limits={min_temp=40,max_temp=250,min_minutes=30,max_minutes=60},
            zones={{id="a"}}, start=function() end, stop=function() end}))",
         ""},
    };
    for (const auto& c : cases) {
        INFO(c.what);
        Rig r;
        REQUIRE(r.b.t.run("ok, err = pcall(function() " + c.lua + " end)"));
        CHECK(r.b.t.global("ok") == "false");
        const std::string err = r.b.t.global("err");
        CHECK_FALSE(err.empty());
        CHECK(err.find(c.expect) != std::string::npos);
        CHECK(r.sink.dryers.empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "dryer:update converts false to a clear and merges nothing on error",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    REQUIRE(r.b.t.run(register_lua()));
    REQUIRE(r.b.t.run(R"(d:update({ zones = { a = { temperature = 41.5, humidity = false,
        remaining = false, state = "heating", faults = { "sensor" } } } }))"));
    REQUIRE(r.sink.readings.size() == 1);
    REQUIRE(r.sink.readings[0].zones.size() == 1);
    const auto& z = r.sink.readings[0].zones[0];
    CHECK(z.first == "a");
    REQUIRE(z.second.temperature_c.has_value());
    CHECK(*z.second.temperature_c == 41.5f);
    REQUIRE(z.second.humidity_pct.has_value());
    CHECK(std::isnan(*z.second.humidity_pct));
    CHECK(z.second.remaining_min == std::optional<int>(-1));
    CHECK(z.second.active == std::optional<bool>(true));
    CHECK(z.second.phase == std::optional<helix::DryingPhase>(helix::DryingPhase::Heating));
    REQUIRE(z.second.faults.has_value());
    CHECK(*z.second.faults == std::vector<helix::HeaterFault>{helix::HeaterFault::SensorFault});
    CHECK_FALSE(z.second.target_temp_c.has_value());

    REQUIRE(r.b.t.run(
        R"(ok, err = pcall(function() d:update({ zones = { a = { humidity = 140 } } }) end))"));
    CHECK(r.b.t.global("ok") == "false");
    CHECK(r.sink.readings.size() == 1);

    for (const char* bad :
         {"remaining = -1", "remaining = 2881", "duration = -5", "keep_dry = 1"}) {
        INFO(bad);
        REQUIRE(r.b.t.run(std::string("ok, err = pcall(function() d:update({ zones = { a = { ") +
                          bad + " } } }) end)"));
        CHECK(r.b.t.global("ok") == "false");
    }
    CHECK(r.sink.readings.size() == 1);

    REQUIRE(r.b.t.run(R"(ok, err = pcall(function() d:update({ colour = 1 }) end))"));
    CHECK(r.b.t.global("ok") == "false");
    CHECK(r.sink.readings.size() == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "the sink's control.start runs the Lua start with whole values",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    REQUIRE(r.b.t.run(register_lua()));
    auto& control = r.sink.dryers["vds"].control;
    CHECK(control.start("a", 55, 480).success());
    CHECK(r.b.t.global("started") == "a/55/480");
    CHECK(control.stop("b").success());
    CHECK(r.b.t.global("stopped") == "b");
    CHECK(control.set_keep_dry("a", true).success());
    CHECK(r.b.t.global("kept") == "a/true");
}

TEST_CASE_METHOD(LVGLTestFixture, "a start callback that raises three times faults the runtime",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    helix::LogCapture logs;
    REQUIRE(r.b.t.run(R"(
        d = helix.dryer.register({
            id = "bad", name = "Bad",
            limits = { min_temp = 40, max_temp = 70, min_minutes = 30, max_minutes = 60 },
            zones = { { id = "a", label = "A" } },
            start = function() error("boom") end,
            stop = function() end,
        })
    )"));
    auto control = r.sink.dryers["bad"].control;
    control.start("a", 50, 60);
    control.start("a", 50, 60);
    CHECK_FALSE(r.b.t.rt->faulted());
    control.start("a", 50, 60);
    CHECK(r.b.t.rt->faulted());
    // A faulted runtime refuses further entries; the held closure says so.
    CHECK_FALSE(control.start("a", 50, 60).success());
}

TEST_CASE_METHOD(LVGLTestFixture, "closing the runtime drops the owner and disarms held closures",
                 "[plugin][lua_bindings_dryer]") {
    FakeSink sink;
    auto b = std::make_unique<BoundRuntime>(std::vector<Installer>{&install_dryer_bindings});
    b->backend.dryers = &sink;
    REQUIRE(b->t.run(register_lua()));
    sd::DryerControl held = sink.dryers["vds"].control;
    b.reset();
    REQUIRE(sink.removed_owners.size() == 1);
    CHECK(sink.removed_owners[0] == "plugin:test-plugin");
    // The runtime is gone: the closure refuses instead of entering it.
    CHECK_FALSE(held.start("a", 55, 480).success());
    CHECK_FALSE(held.stop("a").success());
    CHECK_FALSE(held.set_keep_dry("a", false).success());
}

TEST_CASE_METHOD(LVGLTestFixture, "dryer:remove releases the dryer and a stale handle raises",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    REQUIRE(r.b.t.run(register_lua()));
    REQUIRE(r.b.t.run("d:remove()"));
    CHECK(r.sink.removed_dryers == std::vector<std::string>{"vds"});
    REQUIRE(r.b.t.run("ok = pcall(function() d:update({ offline = true }) end)"));
    CHECK(r.b.t.global("ok") == "false");
    CHECK(r.sink.readings.empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "re-registering an id replaces the old handle",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    REQUIRE(r.b.t.run(register_lua()));
    REQUIRE(r.b.t.run("old = d"));
    REQUIRE(r.b.t.run(register_lua()));
    REQUIRE(r.b.t.run("ok = pcall(function() old:update({ offline = true }) end)"));
    CHECK(r.b.t.global("ok") == "false");
    REQUIRE(r.b.t.run("d:update({ offline = true })"));
    CHECK(r.sink.readings.size() == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "register, update and remove raise inside a menu check",
                 "[plugin][lua_bindings_dryer]") {
    // A fresh runtime per call: three errors on one runtime reach its fault limit.
    for (const char* fn : {"reg", "upd", "rem"}) {
        INFO(fn);
        Rig r;
        REQUIRE(r.b.t.run(register_lua()));
        REQUIRE(r.b.t.run(R"(
            function reg() helix.dryer.register({}) end
            function upd() d:update({ offline = true }) end
            function rem() d:remove() end
        )"));
        helix::LogCapture logs;
        lua_State* L = r.b.t.rt->state();
        lua_getglobal(L, fn);
        int ref = r.b.t.rt->ref_value(L, -1);
        lua_pop(L, 1);
        CHECK_FALSE(r.b.t.rt->call_sync(ref, {}, {}));
        CHECK(logs.has_line_with({"not allowed in a menu check"}));
        CHECK_FALSE(r.b.t.rt->faulted());
        CHECK(r.sink.readings.empty());
        CHECK(r.sink.removed_dryers.empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "helix.dryer.native returns the sink's answer",
                 "[plugin][lua_bindings_dryer]") {
    Rig r;
    REQUIRE(r.b.t.run(R"(a = helix.dryer.native("ff_vds"))"));
    CHECK(r.b.t.global("a") == "false");
    CHECK(r.sink.last_native_query == "ff_vds");
    r.sink.native_answer = true;
    REQUIRE(r.b.t.run(R"(b = helix.dryer.native("ff_vds"))"));
    CHECK(r.b.t.global("b") == "true");
    CHECK_FALSE(r.b.t.run(R"(helix.dryer.native(""))"));
    CHECK_FALSE(r.b.t.run(R"(helix.dryer.native("bad\nname"))"));
    CHECK_FALSE(r.b.t.run(R"(helix.dryer.native(string.rep("x", 65)))"));
}

TEST_CASE_METHOD(LVGLTestFixture, "helix.dryer raises when the backend has no dryer sink",
                 "[plugin][lua_bindings_dryer]") {
    BoundRuntime b({&install_dryer_bindings});
    for (const char* lua : {R"(helix.dryer.native("ff_vds"))", "helix.dryer.register({})"}) {
        INFO(lua);
        REQUIRE(b.t.run(std::string("ok, err = pcall(function() ") + lua + " end)"));
        CHECK(b.t.global("ok") == "false");
        CHECK(b.t.global("err").find("helix.dryer is not available") != std::string::npos);
    }
}

#endif // HELIX_HAS_PLUGINS
