// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A Moonraker can hold its socket open and still fail or never answer a request discovery
// needs, for as long as one of its components blocks. No reconnect and no notify_klippy_ready
// has to follow, so the health tick runs a failed pass again (prestonbrown/helixscreen#2384).

#include "../lvgl_test_fixture.h"
#include "../test_helpers/failing_discovery_client.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "moonraker_events.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "tool_state.h"

#include <chrono>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::test::FailingDiscoveryClient;
using std::chrono::seconds;

namespace {

class DiscoveryRetryFixture : public LVGLTestFixture {
  public:
    DiscoveryRetryFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        get_printer_state().init_subjects(false);
        client_.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
        client_.register_event_handler([this](const MoonrakerEvent& e) {
            announced_ += e.type == MoonrakerEventType::DISCOVERY_FAILED ? 1 : 0;
        });
    }

    ~DiscoveryRetryFixture() override {
        client_.register_event_handler(nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    void discover() {
        client_.discover([this]() { ++completions_; });
    }

    std::chrono::milliseconds stall_limit() {
        return MoonrakerClientTestAccess::discovery_stall_limit(client_);
    }

    /// One health tick @p after from now.
    void tick_after(std::chrono::milliseconds after) {
        MoonrakerClientTestAccess::health_tick_at(client_,
                                                  std::chrono::steady_clock::now() + after);
        helix::ui::UpdateQueue::instance().drain();
    }

    helix::testing::ShutdownFirst<FailingDiscoveryClient> client_;
    int completions_ = 0;
    int announced_ = 0;
};

} // namespace

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery retry: a request it needs fails, then answers, and discovery completes",
                 "[discovery][discovery_retry]") {
    const std::string method = GENERATE(as<std::string>{}, "printer.objects.list", "server.info",
                                        "printer.info", "printer.objects.subscribe");
    const bool timed_out = GENERATE(true, false);
    // A refused subscription would be refused again: discovery completes on it instead.
    if (method == "printer.objects.subscribe" && !timed_out) {
        return;
    }
    INFO(method << (timed_out ? " times out" : " answers an error"));
    if (timed_out) {
        client_.time_out(method);
    } else {
        client_.failing[method] = MoonrakerError::from_json_rpc(
            json{{"code", 503}, {"message", "Server is busy"}}, method);
    }

    discover();
    REQUIRE(client_.requests[method] == 1);
    REQUIRE(completions_ == 0);
    CHECK(announced_ == 1);

    client_.failing.clear();
    tick_after(seconds(1));
    CHECK(completions_ == 0); // not before the wait is over
    tick_after(seconds(6));
    CHECK(completions_ == 1);

    // Completion is the end of it.
    const auto requests = client_.requests;
    tick_after(seconds(300));
    CHECK(client_.requests == requests);
    CHECK(completions_ == 1);
    CHECK(announced_ == 1);
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery retry: the waits grow to a minute, and only the first failure shows",
                 "[discovery][discovery_retry]") {
    client_.time_out("server.info");
    discover();
    int asked = 1;
    for (int wait : {5, 10, 20, 40, 60, 60, 60}) {
        INFO("attempt " << asked << ", wait " << wait << "s");
        tick_after(seconds(wait - 1));
        CHECK(client_.requests["server.info"] == asked);
        tick_after(seconds(wait + 1));
        CHECK(client_.requests["server.info"] == ++asked);
    }
    CHECK(announced_ == 1);
    CHECK(client_.silent_failures == asked - 1);
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery retry: object queries that hang raise no toast on a retry",
                 "[discovery][discovery_retry]") {
    // Moonraker itself answers; whatever it has to ask Klipper times out. The tool
    // offsets are asked for from every pass's hardware callback.
    auto& tools = ToolState::instance();
    tools.deinit_subjects();
    tools.init_subjects(false);
    PrinterDiscovery changer;
    changer.parse_objects(json{"toolchanger", "tool T0", "tool T1", "extruder", "extruder1"});
    tools.init_tools(changer);
    client_.set_on_hardware_discovered(
        [&](const PrinterDiscovery&) { tools.query_tool_offsets(&client_, changer); });
    client_.time_out("printer.objects.query");
    client_.time_out("printer.objects.subscribe");
    discover();
    REQUIRE(announced_ == 1);
    const int queries = client_.requests["printer.objects.query"];
    REQUIRE(queries >= 3); // the offsets, the configfile and at least one MCU

    client_.loud_failures.clear();
    client_.silent_failures = 0;
    tick_after(seconds(6));
    REQUIRE(client_.requests["printer.objects.query"] == 2 * queries);
    for (const auto& [method, count] : client_.loud_failures) {
        INFO(method);
        CHECK(count == 0);
    }
    CHECK(client_.silent_failures == queries + 1);

    client_.set_on_hardware_discovered(nullptr);
    tools.deinit_subjects();
}

TEST_CASE_METHOD(DiscoveryRetryFixture, "Discovery retry: a new connection or a close cancels it",
                 "[discovery][discovery_retry]") {
    client_.time_out("printer.objects.list");
    discover();
    REQUIRE(client_.requests["printer.objects.list"] == 1);
    client_.failing.clear();

    SECTION("the socket closes") {
        MoonrakerClientTestAccess::fire_ws_close(client_);
    }
    SECTION("the client disconnects") {
        client_.MoonrakerClient::disconnect();
    }
    SECTION("a printer switch connects elsewhere") {
        MoonrakerClientTestAccess::begin_connection(client_);
    }
    tick_after(seconds(300));
    CHECK(client_.requests["printer.objects.list"] == 1);
    CHECK(completions_ == 0);
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery retry: a pass started meanwhile takes the retry's place",
                 "[discovery][discovery_retry]") {
    client_.time_out("server.info");
    discover();
    client_.failing.clear();

    // notify_klippy_ready.
    discover();
    REQUIRE(completions_ == 1);
    tick_after(seconds(300));
    CHECK(completions_ == 1);
    CHECK(client_.requests["printer.objects.list"] == 1);
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery retry: a caller that handles the error itself is not retried",
                 "[discovery][discovery_retry]") {
    client_.time_out("server.info");
    int errors = 0;
    client_.discover([this]() { ++completions_; }, [&](const std::string&) { ++errors; });
    CHECK(errors == 1);
    client_.failing.clear();
    tick_after(seconds(300));
    CHECK(errors == 1);
    CHECK(completions_ == 0);
}

// A pass whose next reply never arrives ends with no subscription. The health tick
// starts it again once it has gone a request timeout and more without moving
// (prestonbrown/helixscreen#2273).

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery stall: a pass stuck on an unanswered reply is started again",
                 "[discovery][discovery_stall]") {
    client_.hold_method = "printer.info";
    discover();
    REQUIRE(client_.requests["printer.info"] == 1);
    REQUIRE(completions_ == 0);

    // Within a request timeout the reply may still come: the pass is left alone.
    tick_after(stall_limit() - seconds(1));
    REQUIRE(client_.requests["printer.info"] == 1);

    // notify_klippy_ready, a reconnect or the wizard: a new attempt, not a restart.
    tick_after(stall_limit() + seconds(1));
    REQUIRE(client_.requests["printer.info"] == 2);
    discover();
    REQUIRE(client_.requests["printer.info"] == 3);

    // It waits the first limit again, then restarts with its own callback.
    client_.hold_method.clear();
    tick_after(stall_limit() + seconds(1));
    CHECK(client_.requests["printer.info"] == 4);
    CHECK(completions_ == 1);
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery stall: a pass still stuck after three restarts fails",
                 "[discovery][discovery_stall]") {
    std::string reason;
    int failures = 0;
    client_.hold_method = "printer.info";
    client_.discover([this]() { ++completions_; },
                     [&](const std::string& why) {
                         ++failures;
                         reason = why;
                     });
    for (int backoff : {1, 2, 4}) {
        tick_after(stall_limit() * backoff + seconds(1));
    }
    REQUIRE(client_.requests["printer.info"] == 4);
    REQUIRE(failures == 0);

    tick_after(stall_limit() * 8 + seconds(1));
    REQUIRE(client_.requests["printer.info"] == 4);
    REQUIRE(failures == 1);
    CHECK(reason.find("printer.info") != std::string::npos);

    // Failed is a result: nothing is waited on any more.
    tick_after(stall_limit() * 32);
    CHECK(client_.requests["printer.info"] == 4);
    CHECK(failures == 1);
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery stall: a finished, deferred or closed pass is never started again",
                 "[discovery][discovery_stall]") {
    enum class How { Completed, Deferred, SocketClosed };
    const How how = GENERATE(How::Completed, How::Deferred, How::SocketClosed);
    CAPTURE(static_cast<int>(how));

    if (how == How::Deferred) {
        // It has its answer; notify_klippy_ready runs the next pass.
        client_.set_klippy_state(MoonrakerClientMock::KlippyState::STARTUP);
    } else if (how == How::SocketClosed) {
        client_.hold_method = "printer.info";
    }
    discover();
    if (how == How::SocketClosed) {
        // The next connection runs its own discovery from the open.
        MoonrakerClientTestAccess::fire_ws_close(client_);
    }
    client_.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client_.hold_method.clear();

    const std::string asked = how == How::Deferred ? "server.info" : "printer.info";
    REQUIRE(client_.requests[asked] == 1);
    tick_after(stall_limit() * 3);
    CHECK(client_.requests[asked] == 1);
    CHECK(completions_ == (how == How::Completed ? 1 : 0));
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Discovery retry: a pass that stalls through its restarts is retried too",
                 "[discovery][discovery_retry]") {
    const auto limit = stall_limit();
    client_.hold_method = "machine.system_info";
    discover();
    for (int backoff : {1, 2, 4, 8}) {
        tick_after(limit * backoff + seconds(1));
    }
    REQUIRE(client_.requests["machine.system_info"] == 4);
    REQUIRE(announced_ == 1);

    client_.hold_method.clear();
    tick_after(limit * 8 + seconds(8));
    CHECK(completions_ == 1);
}

TEST_CASE_METHOD(
    DiscoveryRetryFixture,
    "Discovery retry: a server.info that keeps saying startup is asked ever less often",
    "[discovery][discovery_retry][klippy_poll]") {
    // Klipper itself is up: only Moonraker's own view of it lags behind.
    client_.replies["server.info"] = {{"klippy_state", "startup"}};
    client_.replies["printer.info"] = {{"state", "ready"}, {"state_message", "Printer is ready"}};
    client_.add_connected_observer("test_retry", [this] { discover(); });
    discover();
    const int before = client_.requests["server.info"];

    tick_after(seconds(0));
    CHECK(client_.requests["server.info"] == before + 1);
    tick_after(seconds(4));
    CHECK(client_.requests["server.info"] == before + 1);
    tick_after(seconds(6));
    CHECK(client_.requests["server.info"] == before + 2);
    tick_after(seconds(12));
    CHECK(client_.requests["server.info"] == before + 2);

    client_.replies.clear();
    tick_after(seconds(17));
    CHECK(completions_ == 1);
    client_.remove_connected_observer("test_retry");
}

TEST_CASE_METHOD(DiscoveryRetryFixture,
                 "Klippy poll: a deferred discovery outlasts the poll's bound",
                 "[discovery][discovery_retry][klippy_poll]") {
    client_.replies["server.info"] = {{"klippy_state", "startup"}};
    client_.replies["printer.info"] = {{"state", "startup"}, {"state_message", ""}};
    discover();
    REQUIRE(MoonrakerClientTestAccess::klippy_state_polling(client_));

    MoonrakerClientTestAccess::age_klippy_state_poll(client_, seconds(121));
    const int asked = client_.requests["printer.info"];
    tick_after(seconds(0));
    tick_after(seconds(0));
    CHECK(client_.requests["printer.info"] == asked); // slowed down
    REQUIRE(MoonrakerClientTestAccess::klippy_state_polling(client_));

    client_.add_connected_observer("test_retry", [this] { discover(); });
    completions_ = 0;
    client_.replies.clear();
    client_.replies["printer.info"] = {{"state", "ready"}, {"state_message", ""}};
    MoonrakerClientTestAccess::age_klippy_state_poll_request(client_, seconds(61));
    tick_after(seconds(0));
    tick_after(seconds(70));
    CHECK(completions_ >= 1);
    client_.remove_connected_observer("test_retry");
}
