// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/plugin_test_support.h"
#include "core/update_queue.h"
#include "lua_bindings.h"
#include "plugin_backend.h"

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {
void drain() {
    helix::ui::UpdateQueue::instance().drain();
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "queried values come first, then deltas to whoever subscribed",
                 "[plugin][lua][subscribe]") {
    BoundRuntime b({&install_moonraker_bindings});
    REQUIRE(b.t.run(R"(
        got = {}
        helix.moonraker.subscribe({ extruder = { "temperature" } }, function(s, snapshot)
            got[#got + 1] = "ext:" .. tostring(s.extruder and s.extruder.temperature) .. "/" ..
                            tostring(s.extruder and s.extruder.target) .. ":" .. tostring(snapshot)
        end)
    )"));
    REQUIRE(b.fake.requests.size() == 1);
    CHECK(b.fake.requests[0].a == "printer.objects.query");
    CHECK(b.fake.requests[0].params == json{{"objects", {{"extruder", {"temperature"}}}}});
    b.fake.requests[0].reply(RpcResult{
        true, query_reply({{"extruder", {{"temperature", 210.5}, {"target", 215}}}}), {}});
    drain();
    REQUIRE(b.t.run("r = table.concat(got, ',')"));
    CHECK(b.t.global("r") == "ext:210.5/nil:true"); // a field it did not list is not handed over

    // `true` asks for the whole object, and only the matching subscription hears a delta.
    REQUIRE(b.t.run(R"(
        helix.moonraker.subscribe({ heater_bed = true }, function(s, snapshot)
            got[#got + 1] = "bed:" .. tostring(s.heater_bed and s.heater_bed.temperature) .. "/" ..
                            tostring(s.heater_bed and s.heater_bed.power) .. ":" ..
                            tostring(snapshot)
        end)
    )"));
    REQUIRE(b.fake.status.size() == 1);
    CHECK(b.fake.notify.empty());
    b.fake.requests.back().reply(RpcResult{true, query_reply(json::object()), {}});
    drain();
    REQUIRE(b.t.run("got = {}"));
    b.fake.status[0](delta_frame({{"heater_bed", {{"temperature", 60.0}, {"power", 0.4}}}}));
    drain();
    REQUIRE(b.t.run("r = table.concat(got, ',')"));
    CHECK(b.t.global("r") == "bed:60.0/0.4:false");
}

TEST_CASE_METHOD(LVGLTestFixture, "a query that fails after the runtime closed logs its plugin",
                 "[plugin][lua][subscribe]") {
    BoundRuntime b({&install_moonraker_bindings});
    REQUIRE(b.t.run(R"(
        helix.moonraker.subscribe({ extruder = { "temperature" } }, function(s) end)
    )"));
    b.fake.status[0](whole_objects_frame({{"extruder", {{"temperature", 20.0}}}}, true));
    drain();
    REQUIRE(b.fake.requests.size() == 2);

    // Both replies land after the runtime is gone; under ASAN a read of its id
    // through the freed runtime fails this case.
    b.t.rt.reset();
    helix::LogCapture logs;
    for (auto& r : b.fake.requests)
        r.reply(RpcResult{false, json(), "klippy disconnected"});
    drain();
    CHECK(logs.count_containing("[plugin test-plugin] initial subscribe query failed") == 1);
    CHECK(logs.count_containing("[plugin test-plugin] subscription snapshot query failed") == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "cancel shrinks the set; closing the runtime clears it",
                 "[plugin][lua][subscribe]") {
    BoundRuntime b({&install_moonraker_bindings});
    REQUIRE(b.t.run(R"(
        a = helix.moonraker.subscribe({ extruder = { "temperature" } }, function(s) end)
        w = helix.moonraker.subscribe({ heater_bed = true }, function(s) end)
    )"));
    REQUIRE(b.fake.object_sets.back().second ==
            json{{"extruder", {"temperature"}}, {"heater_bed", nullptr}});
    REQUIRE(b.t.run("a:cancel()"));
    REQUIRE(b.fake.object_sets.back().second == json{{"heater_bed", nullptr}});
    b.t.rt.reset();
    REQUIRE(b.fake.object_sets.back() ==
            std::make_pair(std::string("test-plugin"), json::object()));
    CHECK(b.fake.status_unregistered == 1);
}

#endif // HELIX_HAS_PLUGINS
