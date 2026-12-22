// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../test_fixtures.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "connection_state.h"
#include "lua_bindings.h"
#include "plugin_host.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {

json watcher_block(const json& settings) {
    json block = enabled("print-watcher", {"http"});
    block["settings"]["print-watcher"] = settings;
    return block;
}

json ntfy_settings(const std::string& dest = "my-topic") {
    return json{{"service", "ntfy"}, {"dest", dest}};
}

void set_str(const char* subject, const char* value) {
    lv_subject_set_string(lv_xml_get_subject(nullptr, subject), value);
}

void set_int(const char* subject, int value) {
    lv_subject_set_int(lv_xml_get_subject(nullptr, subject), value);
}

std::string watcher_str(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}

int watcher_int(const char* name) {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
}

void set_connection(helix::ConnectionState state) {
    set_int("printer_connection_state", static_cast<int>(state));
    drain();
}

/// Every string the plugin puts on screen, for proving a secret reaches none.
std::string visible_text() {
    std::string all;
    for (const char* name :
         {"status_text", "last_event", "last_file", "dest_line", "dest_hint", "word"}) {
        all += watcher_str((std::string("print-watcher__") + name).c_str()) + "\n";
    }
    for (int i = 1; i <= 5; ++i) {
        for (const char* part : {"_ev", "_det"}) {
            all += watcher_str(("print-watcher__log" + std::to_string(i) + part).c_str()) + "\n";
        }
    }
    return all;
}

/// The tile told its size, as the home panel does on placement.
void size_tile(HostRig& rig, int cols, int rows, int w, int h) {
    LuaRuntime* rt = rig.host->runtime("print-watcher");
    REQUIRE(rt);
    LuaRuntime::PushFn push = [=](lua_State* co) {
        lua_pushinteger(co, cols);
        lua_pushinteger(co, rows);
        lua_pushinteger(co, w);
        lua_pushinteger(co, h);
        return 4;
    };
    REQUIRE(dispatch_widget_hook(*rt, "print-watcher__tile", WidgetHook::Size, push));
    drain();
}

/// Printer subjects are global and outlive each case, so every case starts
/// from a known state: standby before load (the plugin snapshots it), with a
/// seeded filename and progress.
void reset_printer(const char* file) {
    set_str("print_state", "standby");
    set_str("print_filename", file);
    set_int("print_progress", 43);
    drain();
}

/// Drains the queue so a state edge reaches its http request (or its refusal).
void edge(const char* state) {
    set_str("print_state", state);
    drain();
}

/// Answers every http request since `next` with `status`, settling each send.
void answer_http(HostRig& rig, size_t& next, int status) {
    while (next < rig.fake.requests.size()) {
        auto& r = rig.fake.requests[next++];
        if (r.kind == "http")
            r.reply(RpcResult{true, json{{"status", status}, {"body", ""}}, {}});
    }
    drain();
}

size_t http_count(HostRig& rig) {
    size_t n = 0;
    for (const auto& r : rig.fake.requests)
        if (r.kind == "http")
            ++n;
    return n;
}

FakeBackend::Request* last_http(HostRig& rig) {
    for (auto it = rig.fake.requests.rbegin(); it != rig.fake.requests.rend(); ++it)
        if (it->kind == "http")
            return &*it;
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "state edges classify and post to ntfy, one at a time",
                 "[plugin][example]") {
    reset_printer("benchy.gcode");
    HostRig rig(watcher_block(ntfy_settings()));
    rig.host->load_from("examples/plugins");
    size_tile(rig, 4, 2, 480, 230); // wide enough for all four events
    size_t next = 0;

    edge("printing");
    REQUIRE(http_count(rig) == 1);
    {
        const auto& r = *last_http(rig);
        CHECK(r.a == "POST");
        CHECK(r.b == "https://ntfy.sh/my-topic");
        CHECK(r.c == "Started: benchy.gcode (43%)");
        CHECK(r.params.value("X-Title", "") == "Started");
    }
    answer_http(rig, next, 200);
    CHECK(watcher_str("print-watcher__status_text") == "sent");

    edge("paused");
    edge("printing"); // queued behind the paused send
    REQUIRE(http_count(rig) == 2);
    CHECK(last_http(rig)->c == "Paused: benchy.gcode (43%)");
    answer_http(rig, next, 200);
    REQUIRE(http_count(rig) == 3); // the queue only now started the resumed send
    CHECK(last_http(rig)->c == "Resumed: benchy.gcode (43%)");
    answer_http(rig, next, 200); // resumed settles, so the next edge can send

    set_int("print_progress", 100);
    edge("complete");
    REQUIRE(http_count(rig) == 4);
    CHECK(last_http(rig)->c == "Completed: benchy.gcode (100%)");
    answer_http(rig, next, 200);

    // The ring carries the four events, newest first, after each one settles.
    CHECK(watcher_str("print-watcher__log1_ev") == "Completed");
    CHECK(watcher_str("print-watcher__log2_ev") == "Resumed");
    CHECK(watcher_str("print-watcher__log4_ev") == "Started");
    CHECK(watcher_int("print-watcher__has_events") == 1);
}

TEST_CASE_METHOD(XMLTestFixture, "each service posts the event to its own address and shape",
                 "[plugin][example]") {
    struct Row {
        const char* service;
        const char* dest;
        const char* url;
        json body;
    };
    const Row rows[] = {
        {"Discord",
         "https://discord.com/api/webhooks/1/abc",
         "https://discord.com/api/webhooks/1/abc",
         {{"content", "Started: cube.gcode (43%)"}}},
        {"Telegram",
         "123456:ABC-def@98765",
         "https://api.telegram.org/bot123456:ABC-def/sendMessage",
         {{"chat_id", "98765"}, {"text", "Started: cube.gcode (43%)"}}},
        {"Webhook",
         "https://example.com/hook",
         "https://example.com/hook",
         {{"event", "started"}, {"filename", "cube.gcode"}, {"progress", 43}}},
    };
    for (const Row& row : rows) {
        CAPTURE(row.service);
        reset_printer("cube.gcode");
        HostRig rig(watcher_block(json{{"service", row.service}, {"dest", row.dest}}));
        rig.host->load_from("examples/plugins");
        edge("printing");
        REQUIRE(http_count(rig) == 1);
        const auto& r = *last_http(rig);
        CHECK(r.b == row.url);
        const json body = json::parse(r.c);
        for (const auto& [key, value] : row.body.items()) {
            CHECK(body.value(key, json()) == value);
        }
        if (std::string(row.service) == "Discord") {
            CHECK(r.params.value("Content-Type", "") == "application/json");
        }
    }
}

TEST_CASE_METHOD(XMLTestFixture, "an empty destination is refused before the network",
                 "[plugin][example]") {
    reset_printer("benchy.gcode");
    HostRig rig(watcher_block(ntfy_settings("")));
    rig.host->load_from("examples/plugins");
    edge("printing");
    CHECK(http_count(rig) == 0);
    CHECK(watcher_str("print-watcher__status_text") == "destination not set");
    CHECK(watcher_str("print-watcher__log1_det").find("bad dest") != std::string::npos);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "a failed send shows a fixed phrase and no screen or log the token",
                 "[plugin][example]") {
    struct Row {
        RpcResult reply;
        const char* status;
    };
    const Row rows[] = {
        {{true, json{{"status", 500}, {"body", ""}}, {}}, "HTTP 500"},
        // The backend's own error text names the request URL, token included.
        {{false, {}, "request to https://api.telegram.org/bot123456:SECRETtok/sendMessage failed"},
         "network error"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.status);
        reset_printer("benchy.gcode");
        helix::TextLogCapture log;
        HostRig rig(
            watcher_block(json{{"service", "Telegram"}, {"dest", "123456:SECRETtok@98765"}}));
        rig.host->load_from("examples/plugins");
        edge("printing");
        REQUIRE(http_count(rig) == 1);
        last_http(rig)->reply(row.reply);
        drain();

        CHECK(watcher_int("print-watcher__sev") == 2);
        CHECK(watcher_str("print-watcher__status_text") == row.status);
        CHECK(watcher_str("print-watcher__log1_det").find("failed") != std::string::npos);
        CHECK(log.contains(std::string("notify failed: ") + row.status));
        CHECK(visible_text().find("SECRETtok") == std::string::npos);
        CHECK_FALSE(log.contains("SECRETtok"));
    }

    // The destination itself is masked on screen.
    reset_printer("benchy.gcode");
    HostRig rig(watcher_block(
        json{{"service", "Discord"}, {"dest", "https://discord.com/api/webhooks/1/SECRETtoken"}}));
    rig.host->load_from("examples/plugins");
    CHECK(watcher_str("print-watcher__dest_line") == "Discord \xC2\xB7 discord.com/...oken");
    CHECK(visible_text().find("SECRET") == std::string::npos);

    REQUIRE(rig.host->set_setting("print-watcher", "service", "Telegram"));
    REQUIRE(rig.host->set_setting("print-watcher", "dest", "123456:SECRETtok@98765"));
    CHECK(watcher_str("print-watcher__dest_line") == "Telegram \xC2\xB7 api.telegram.org/...8765");
    CHECK(visible_text().find("SECRET") == std::string::npos);
}

TEST_CASE_METHOD(XMLTestFixture, "only a running print's end is announced, and no connect's state",
                 "[plugin][example]") {
    reset_printer("benchy.gcode");
    {
        HostRig rig(watcher_block(ntfy_settings()));
        rig.host->load_from("examples/plugins");
        size_t next = 0;
        // Klipper rests in "complete" after the last job; a screen reboot reads that.
        set_connection(helix::ConnectionState::CONNECTED);
        edge("complete");
        CHECK(http_count(rig) == 0);
        // The settle window ends on a timer: an idle printer reports no change.
        process_lvgl(5100);

        struct Step {
            const char* end;
            const char* title;
            const char* message;
        };
        const Step steps[] = {{"cancelled", "Canceled", "Canceled: benchy.gcode (43%)"},
                              {"error", "Failed", "Failed: benchy.gcode (43%)"}};
        size_t sent = 0;
        for (const Step& step : steps) {
            CAPTURE(step.end);
            edge("printing");
            REQUIRE(http_count(rig) == ++sent);
            CHECK(last_http(rig)->c == "Started: benchy.gcode (43%)");
            answer_http(rig, next, 200);
            edge(step.end);
            REQUIRE(http_count(rig) == ++sent);
            CHECK(last_http(rig)->c == step.message);
            CHECK(last_http(rig)->params.value("X-Title", "") == step.title);
            answer_http(rig, next, 200);
        }
        // Moving from one resting state to another ends no print.
        edge("cancelled");
        edge("complete");
        CHECK(http_count(rig) == sent);
    }

    // A connect mid-print is silent until the print ends.
    reset_printer("benchy.gcode");
    set_connection(helix::ConnectionState::DISCONNECTED); // so CONNECTED below is an edge
    HostRig rig(watcher_block(ntfy_settings()));
    rig.host->load_from("examples/plugins");
    set_connection(helix::ConnectionState::CONNECTED);
    edge("printing");
    CHECK(http_count(rig) == 0);
    process_lvgl(5100);
    set_int("print_progress", 100);
    edge("complete");
    REQUIRE(http_count(rig) == 1);
    CHECK(last_http(rig)->c == "Completed: benchy.gcode (100%)");
}

TEST_CASE_METHOD(XMLTestFixture, "include_filename off keeps the filename out of every payload",
                 "[plugin][example]") {
    reset_printer("secret-part.gcode");
    json ntfy = ntfy_settings();
    ntfy["include_filename"] = false;
    {
        HostRig rig(watcher_block(ntfy));
        rig.host->load_from("examples/plugins");
        edge("printing");
        REQUIRE(http_count(rig) == 1);
        CHECK(last_http(rig)->c == "Started (43%)");
    }
    reset_printer("secret-part.gcode");
    {
        HostRig rig(watcher_block(json{{"service", "Webhook"},
                                       {"dest", "https://example.com/hook"},
                                       {"include_filename", false}}));
        rig.host->load_from("examples/plugins");
        edge("printing");
        REQUIRE(http_count(rig) == 1);
        const json body = json::parse(last_http(rig)->c);
        CHECK_FALSE(body.contains("filename"));
        CHECK(last_http(rig)->c.find("secret-part") == std::string::npos);
        CHECK(body.value("event", "") == "started");
    }
}

#endif // HELIX_HAS_PLUGINS
