// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../lvgl_test_fixture.h"
#include "../test_helpers/plugin_test_support.h"
#include "core/update_queue.h"
#include "lua_bindings.h"

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {
SettingDecl step_decl() {
    SettingDecl d;
    d.key = "step";
    d.label = "Step";
    d.type = SettingType::Int;
    d.min = 1;
    d.max = 20;
    d.default_value = 5;
    return d;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "http needs its permission and a web URL",
                 "[plugin][bindings][io]") {
    BoundRuntime b({&install_io_bindings});
    CHECK_FALSE(b.t.run(R"(helix.http.get("https://example.com"))"));

    BoundRuntime h({&install_io_bindings}, {Permission::Http});
    CHECK_FALSE(h.t.run(R"(helix.http.get("file:///etc/passwd"))"));
    CHECK_FALSE(h.t.run(R"(helix.http.get("https://x", { headers = { A = 1 } }))"));
    REQUIRE(h.t.run(
        R"(r = helix.http.post("https://example.com/x", { body = "hi", headers = { A = "b" } }))"));
    REQUIRE(h.fake.requests.size() == 1);
    CHECK(h.fake.requests[0].a == "POST");
    CHECK(h.fake.requests[0].b == "https://example.com/x");
    CHECK(h.fake.requests[0].c == "hi");
    CHECK(h.fake.requests[0].params == json{{"A", "b"}});
    h.fake.requests[0].reply(RpcResult{true, json{{"status", 404}, {"body", "nope"}}, {}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(h.t.run("s = r.status .. r.body"));
    CHECK(h.t.global("s") == "404nope");
}

TEST_CASE_METHOD(LVGLTestFixture, "an http body over the plugin memory cap is refused",
                 "[plugin][bindings][io]") {
    BoundRuntime h({&install_io_bindings}, {Permission::Http});
    REQUIRE(h.t.run(R"(r, e = helix.http.post("https://example.com/big"))"));
    REQUIRE(h.fake.requests.size() == 1);
    // It asks for one byte more than the cap has left, to tell a body that fits from one cut short.
    CHECK(h.fake.requests[0].cap == h.t.rt->memory_cap() - h.t.rt->memory_used() + 1);
    h.fake.requests[0].reply(
        RpcResult{true, json{{"status", 200}, {"body", std::string(4 << 20, 'x')}}, {}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(h.t.global("r") == "nil");
    CHECK(h.t.global("e").find("memory cap") != std::string::npos);
    CHECK_FALSE(h.t.rt->faulted());
}

TEST_CASE_METHOD(LVGLTestFixture, "storage needs its permission", "[plugin][bindings][io]") {
    BoundRuntime b({&install_io_bindings});
    CHECK_FALSE(b.t.run(R"(helix.storage.get("x"))"));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a handler registered during on_change is not called for that change",
                 "[plugin][bindings][io]") {
    BoundRuntime b({&install_io_bindings}, {}, {step_decl()});
    REQUIRE(b.t.run(R"(
        log = ""
        helix.settings.on_change("step", function(v)
            log = log .. "a"
            helix.settings.on_change("step", function(w) log = log .. "b" end)
        end)
    )"));
    CHECK(set_plugin_setting(*b.ctx, "step", 9));
    CHECK(b.t.global("log") == "a");
    CHECK(set_plugin_setting(*b.ctx, "step", 10));
    // A runs for both changes (registering B each time); B first fires on the change
    // AFTER the one that registered it.
    CHECK(b.t.global("log") == "aab");
}

#endif // HELIX_HAS_PLUGINS
