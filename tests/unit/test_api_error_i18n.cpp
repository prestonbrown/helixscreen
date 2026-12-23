// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_api_error_i18n.cpp
 * @brief Error text the network layer hands the UI reaches the user in their language.
 *
 * MoonrakerError::localized_message() translates on the main thread while
 * user_message() stays English for any thread; notify_error_tr() carries a
 * WebSocket-thread failure to the main thread before translating; and
 * MoonrakerEvent keeps its untranslated template for the presenter.
 */

#include "ui_error_reporting.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/abort_manager_test_access.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/moonraker_manager_test_access.h"
#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "../test_helpers/scoped_language.h"
#include "../ui_test_utils.h"
#include "abort_manager.h"
#include "ams_backend_afc.h"
#include "core/update_queue.h"
#include "lvgl.h"
#include "moonraker_api_mock.h"
#include "moonraker_auth.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "moonraker_event_routing.h"
#include "moonraker_events.h"
#include "moonraker_manager.h"
#include "moonraker_request_tracker.h"
#include "printer_retarget.h"
#include "printer_state.h"
#include "rpc_error_policy.h"

#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Holds the error callback so the test can answer from a thread of its choosing.
class HeldErrorApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;

    void execute_gcode(const std::string& /*gcode*/, SuccessCallback /*on_success*/,
                       ErrorCallback on_error, uint32_t /*timeout_ms*/ = 0, bool /*silent*/ = false,
                       SuccessCallback /*on_queued*/ = nullptr,
                       bool /*caller_surfaces_errors*/ = true,
                       bool /*bypass_busy_gate*/ = false) override {
        held_error = std::move(on_error);
    }

    ErrorCallback held_error;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AFC G-code timeout toast translates on the main thread",
                 "[api-error-i18n][i18n][afc]") {
    MoonrakerClientMock client;
    helix::PrinterState state;
    HeldErrorApi api{client, state};
    AmsBackendAfc backend{&api, &client};

    std::string shown;
    int calls = 0;
    helix::ui::set_test_notification_warning_hook([&](const std::string& m) {
        shown = m;
        ++calls;
    });

    AfcTestAccess::execute_gcode_notify(backend, std::string("AFC_RESET"), std::string(),
                                        std::string("AFC reset"));
    REQUIRE(api.held_error);

    std::thread ws(
        [&api]() { api.held_error(MoonrakerError::timeout("printer.gcode.script", 30000)); });
    ws.join();
    // The WebSocket thread neither translates nor shows anything.
    CHECK(calls == 0);

    helix::ui::UpdateQueue::instance().drain();
    helix::ui::set_test_notification_warning_hook(nullptr);
    REQUIRE(calls == 1);
    CHECK(shown.find("AFC reset") == 0);
}

// The ESP32 client emits these same factories, so a tag here is a tag on both.
TEST_CASE_METHOD(LVGLTestFixture, "Shared Moonraker client events carry translated templates",
                 "[api-error-i18n][i18n]") {
    struct Expect {
        MoonrakerEvent evt;
        MoonrakerEventType type;
        bool is_error;
    };
    const std::vector<Expect> cases = {
        {moonraker_event::reconnected(), MoonrakerEventType::RECONNECTED, false},
        {moonraker_event::connection_lost_reconnecting(), MoonrakerEventType::CONNECTION_LOST,
         false},
        {moonraker_event::reconnect_stalled(), MoonrakerEventType::CONNECTION_FAILED, true},
        {moonraker_event::rpc_failed("printer.info", "boom"), MoonrakerEventType::RPC_ERROR, true},
        {moonraker_event::request_timed_out("printer.info", 5000),
         MoonrakerEventType::REQUEST_TIMEOUT, false},
        {moonraker_event::subscribe_failed("{}"), MoonrakerEventType::DISCOVERY_FAILED, false},
        {moonraker_event::login_refused(), MoonrakerEventType::LOGIN_REFUSED, true},
    };

    ScopedLanguage de("de");
    for (const auto& c : cases) {
        INFO(c.evt.message);
        CHECK(c.evt.type == c.type);
        CHECK(c.evt.is_error == c.is_error);
        REQUIRE(c.evt.message_tag != nullptr);
        CHECK(c.evt.message == c.evt.render(c.evt.message_tag));
        CHECK(std::string(lv_tr(c.evt.message_tag)) != c.evt.message_tag);
    }
    CHECK(cases[4].evt.message == "Printer command 'printer.info' timed out after 5000ms");
    CHECK(cases[3].evt.details == "printer.info");
}

TEST_CASE("MoonrakerEvent::render tolerates a translation's placeholder count",
          "[api-error-i18n][i18n]") {
    const MoonrakerEvent evt = MoonrakerEvent::translatable(
        MoonrakerEventType::REQUEST_TIMEOUT, "cmd '{}' after {}ms", {"G28", "5000"}, false);
    CHECK(evt.message == "cmd 'G28' after 5000ms");
    CHECK(evt.render("only {}") == "only G28");
    CHECK(evt.render("{} {} {}") == "G28 5000 {}");
    CHECK(evt.render("{ not a placeholder }") == "{ not a placeholder }");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "MoonrakerManager: a refused login prompts for the key, and toasts while a modal "
                 "is up",
                 "[api-error-i18n][api-key]") {
    MoonrakerManager mgr;
    std::vector<std::string> toasts;
    helix::ui::set_test_notification_error_hook(
        [&toasts](const std::string& m) { toasts.push_back(m); });
    const std::string no_key_message = lv_tr(helix::login_refused_message(false));
    REQUIRE(helix::active_printer_credential().api_key.empty());
    REQUIRE(ModalStack::instance().empty());

    MoonrakerManagerTestAccess::present_event(mgr, moonraker_event::login_refused());
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(ModalStack::instance().empty());
    const std::string prompt = helix::test::top_modal_text();
    CHECK(prompt.find(no_key_message) != std::string::npos);
    CHECK(prompt.find(lv_tr("Enter API Key")) != std::string::npos);
    CHECK(toasts.empty());

    MoonrakerManagerTestAccess::present_event(mgr, moonraker_event::login_refused());
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::set_test_notification_error_hook(nullptr);
    ModalStack::instance().clear();

    REQUIRE(toasts.size() == 1);
    CHECK(toasts.front().find(no_key_message) != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Tracker: a printer that refused the login raises no toast per request",
                 "[api-error-i18n][api-key]") {
    helix::AbortManagerTestAccess::reset(helix::AbortManager::instance());
    MoonrakerRequestTracker tracker;
    auto route_failure = [&tracker](uint64_t id) {
        PendingRequest request;
        request.id = id;
        request.method = "server.files.list";
        request.timeout_ms = 60000;
        request.timestamp = std::chrono::steady_clock::now();
        request.intent = helix::rpc_error_policy::CallerIntent{/*silent=*/false,
                                                               /*surfaces_errors=*/false};
        bool error_cb_fired = false;
        request.error_callback = [&error_cb_fired](const MoonrakerError&) {
            error_cb_fired = true;
        };
        std::vector<MoonrakerEvent> events;
        MoonrakerRequestTrackerTestAccess::inject_request(tracker, id, request);
        const json response = {{"jsonrpc", "2.0"},
                               {"id", id},
                               {"error", {{"code", 401}, {"message", "Unauthorized"}}}};
        REQUIRE(tracker.route_response(
            response, [&events](const MoonrakerEvent& e) { events.push_back(e); }));
        // The caller still learns its request failed.
        CHECK(error_cb_fired);
        return events.size();
    };

    helix::moonraker_auth::set_credential({"printer.lan", 7125, ""});
    CHECK(route_failure(5001) == 1);
    helix::moonraker_auth::mark_unauthorized();
    CHECK(route_failure(5002) == 0);
    helix::moonraker_auth::set_credential({});
}
