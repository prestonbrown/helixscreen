// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What the WebSocket client reports to telemetry. A dropped session is a
// websocket/disconnected error; a close this app asked for (disconnect(), an
// expected Klippy restart) is not. A frame Moonraker wrote with a bare NaN is read,
// not reported as a parse error.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class CloseTelemetryFixture : public LVGLTestFixture, public TelemetryTestFixture {
  public:
    CloseTelemetryFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        get_printer_state().init_subjects(false);
        TelemetryManager::instance().set_enabled(true);
        TelemetryManager::instance().clear_queue();
    }

    ~CloseTelemetryFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    int websocket_error_events(const char* code) {
        int n = 0;
        for (const auto& e : TelemetryManager::instance().get_queue_snapshot()) {
            if (e.value("event", "") == "error_encountered" &&
                e.value("category", "") == "websocket" && e.value("code", "") == code) {
                ++n;
            }
        }
        return n;
    }

    int websocket_disconnect_events() {
        return websocket_error_events("disconnected");
    }

    void close_open_session() {
        client_.on_ws_open();
        client_.on_ws_close();
        helix::ui::UpdateQueue::instance().drain();
    }

    MoonrakerClientMock client_;
};

} // namespace

TEST_CASE_METHOD(CloseTelemetryFixture, "Close telemetry: a dropped session is reported",
                 "[telemetry][error][moonraker_ws_telemetry]") {
    close_open_session();
    REQUIRE(websocket_disconnect_events() == 1);
}

TEST_CASE_METHOD(CloseTelemetryFixture,
                 "Close telemetry: a close inside the suppression window is not reported",
                 "[telemetry][error][moonraker_ws_telemetry]") {
    client_.suppress_disconnect_modal(2000);
    close_open_session();
    REQUIRE(websocket_disconnect_events() == 0);
}

TEST_CASE_METHOD(CloseTelemetryFixture,
                 "Close telemetry: a connect attempt that never opened is not reported",
                 "[telemetry][error][moonraker_ws_telemetry]") {
    client_.on_ws_close();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(websocket_disconnect_events() == 0);
}

TEST_CASE_METHOD(CloseTelemetryFixture,
                 "WS telemetry: a status frame carrying a bare NaN is delivered with null",
                 "[telemetry][error][moonraker_ws_telemetry]") {
    nlohmann::json received;
    int calls = 0;
    client_.register_method_callback("notify_proc_stat_update", "nan_probe",
                                     [&](const nlohmann::json& msg) {
                                         received = msg;
                                         ++calls;
                                     });

    client_.on_ws_message(
        R"({"jsonrpc": "2.0", "method": "notify_proc_stat_update", "params": [)"
        R"({"temperature": NaN, "low": -Infinity, "high": Infinity, "name": "NaN probe"}]})");
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(calls == 1);
    const auto& p = received["params"][0];
    CHECK(p["temperature"].is_null());
    CHECK(p["low"].is_null());
    CHECK(p["high"].is_null());
    CHECK(p["name"] == "NaN probe");
    CHECK(websocket_error_events("parse_error") == 0);
    client_.unregister_method_callback("notify_proc_stat_update", "nan_probe");
}

TEST_CASE_METHOD(CloseTelemetryFixture, "WS telemetry: a frame that is not JSON is still reported",
                 "[telemetry][error][moonraker_ws_telemetry]") {
    client_.on_ws_message(R"({"jsonrpc": "2.0", "method": )");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(websocket_error_events("parse_error") == 1);
}

TEST_CASE_METHOD(CloseTelemetryFixture,
                 "WS telemetry: a watched printer leaves the active connection's state alone",
                 "[telemetry][error][moonraker_ws_telemetry][printer-peek]") {
    MoonrakerClientMock watched(MoonrakerClientMock::PrinterType::VORON_24);
    watched.set_watch_only("");
    int lost_notices = 0;
    client_.register_event_handler([&](const MoonrakerEvent& evt) {
        if (evt.type == MoonrakerEventType::CONNECTION_LOST) {
            ++lost_notices;
        }
    });

    client_.on_ws_open();
    const int active_state = helix::telemetry_context::conn_state.code.load();
    watched.on_ws_open();
    watched.on_ws_close();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helix::telemetry_context::conn_state.code.load() == active_state);
    CHECK(websocket_disconnect_events() == 0);

    // The active printer's own drop still tells the user.
    client_.on_ws_close();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lost_notices == 1);
}

TEST_CASE_METHOD(CloseTelemetryFixture,
                 "WS telemetry: a watched printer's frames never write the active printer's state",
                 "[telemetry][error][moonraker_ws_telemetry][printer-peek]") {
    MoonrakerClientMock watched(MoonrakerClientMock::PrinterType::VORON_24);
    watched.set_watch_only("peer-key");
    // Its own key, to its own host: the recorded credential belongs to the active printer.
    CHECK(watched.api_key_for_connect("ws://10.9.8.7:7125/websocket") == "peer-key");
    auto& network = get_printer_state().network_state();
    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    const uint64_t epoch = network.klippy_epoch();
    watched.register_notify_update(
        [](const nlohmann::json&) { throw std::runtime_error("watched callback"); });

    watched.on_ws_open();
    watched.on_ws_message(
        R"({"jsonrpc": "2.0", "method": "notify_klippy_shutdown", "params": []})");
    watched.on_ws_message(R"({"jsonrpc": "2.0", "method": )");
    watched.dispatch_status_update(nlohmann::json{{"webhooks", {{"state", "ready"}}}});
    watched.on_ws_close();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_subject_get_int(network.get_klippy_state_subject()) ==
          static_cast<int>(KlippyState::READY));
    CHECK(network.klippy_epoch() == epoch);
    CHECK(websocket_error_events("parse_error") == 0);
    CHECK(websocket_error_events("status_dispatch_exception") == 0);
}
