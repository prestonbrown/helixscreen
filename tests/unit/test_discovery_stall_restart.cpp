// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A discovery pass whose next reply never arrives ends with no subscription, so the
// screen shows nothing live until the app restarts (prestonbrown/helixscreen#2273).
// The health tick starts such a pass again once it has gone a request timeout and
// more without moving.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "test_helpers/mock_client_subclass.h"

#include <chrono>
#include <map>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Runs the real discovery sequence, and keeps printer.info unanswered while `hold`
/// is set; every other method goes to the mock as usual.
class StallingDiscoveryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb,
                 uint32_t timeout_ms = 0, bool silent = false,
                 std::optional<rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        ++requests[method];
        if (method == "printer.info" && hold) {
            return 1;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    void discover_printer_real(helix::SharedCallback<void()> on_complete,
                               helix::SharedCallback<void(const std::string&)> on_error = nullptr) {
        MoonrakerClient::discover_printer(std::move(on_complete), std::move(on_error));
    }

    bool hold = true;
    std::map<std::string, int> requests;
};

class DiscoveryStallFixture : public LVGLTestFixture {
  public:
    DiscoveryStallFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        get_printer_state().init_subjects(false);
        client_.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    }

    ~DiscoveryStallFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// One health tick @p after from now.
    void tick_after(std::chrono::milliseconds after) {
        MoonrakerClientTestAccess::health_tick_at(client_,
                                                  std::chrono::steady_clock::now() + after);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::chrono::milliseconds stall_limit() {
        return MoonrakerClientTestAccess::discovery_stall_limit(client_);
    }

    helix::testing::ShutdownFirst<StallingDiscoveryClient> client_;
    int completions_ = 0;
};

} // namespace

TEST_CASE_METHOD(DiscoveryStallFixture,
                 "Discovery stall: a pass stuck on an unanswered reply is started again",
                 "[discovery][discovery_stall]") {
    client_.discover_printer_real([this]() { ++completions_; });
    REQUIRE(client_.requests["printer.info"] == 1);
    REQUIRE(completions_ == 0);

    // Within a request timeout the reply may still come: the pass is left alone.
    tick_after(stall_limit() - std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 1);

    // Past it, the pass is started again with the callback it was started with.
    client_.hold = false;
    tick_after(stall_limit() + std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 2);
    REQUIRE(completions_ == 1);
}

TEST_CASE_METHOD(DiscoveryStallFixture,
                 "Discovery stall: each restart waits twice as long as the one before",
                 "[discovery][discovery_stall]") {
    client_.discover_printer_real([this]() { ++completions_; });
    tick_after(stall_limit() + std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 2);

    tick_after(stall_limit() + std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 2);

    tick_after(stall_limit() * 2 + std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 3);
}

TEST_CASE_METHOD(DiscoveryStallFixture,
                 "Discovery stall: a pass still stuck after three restarts fails",
                 "[discovery][discovery_stall]") {
    std::string reason;
    int failures = 0;
    client_.discover_printer_real([this]() { ++completions_; },
                                  [&](const std::string& why) {
                                      ++failures;
                                      reason = why;
                                  });
    for (int backoff : {1, 2, 4}) {
        tick_after(stall_limit() * backoff + std::chrono::seconds(1));
    }
    REQUIRE(client_.requests["printer.info"] == 4);
    REQUIRE(failures == 0);

    tick_after(stall_limit() * 8 + std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 4);
    REQUIRE(failures == 1);
    REQUIRE(reason.find("printer.info") != std::string::npos);

    // Failed is a result: nothing is waited on any more.
    tick_after(stall_limit() * 32);
    REQUIRE(client_.requests["printer.info"] == 4);
    REQUIRE(failures == 1);
}

TEST_CASE_METHOD(DiscoveryStallFixture,
                 "Discovery stall: a pass started from outside waits the first limit again",
                 "[discovery][discovery_stall]") {
    client_.discover_printer_real([this]() { ++completions_; });
    tick_after(stall_limit() + std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 2);

    // notify_klippy_ready, a reconnect or the wizard: a new attempt, not a restart.
    client_.discover_printer_real([this]() { ++completions_; });
    REQUIRE(client_.requests["printer.info"] == 3);
    tick_after(stall_limit() + std::chrono::seconds(1));
    REQUIRE(client_.requests["printer.info"] == 4);
}

TEST_CASE_METHOD(DiscoveryStallFixture, "Discovery stall: a completed pass is never started again",
                 "[discovery][discovery_stall]") {
    client_.hold = false;
    client_.discover_printer_real([this]() { ++completions_; });
    REQUIRE(completions_ == 1);

    tick_after(stall_limit() * 3);
    REQUIRE(client_.requests["printer.info"] == 1);
    REQUIRE(completions_ == 1);
}

TEST_CASE_METHOD(DiscoveryStallFixture,
                 "Discovery stall: a pass the Klippy gate deferred is not started again",
                 "[discovery][discovery_stall]") {
    // A deferred pass has its answer; notify_klippy_ready runs the next one.
    client_.set_klippy_state(MoonrakerClientMock::KlippyState::STARTUP);
    client_.discover_printer_real([this]() { ++completions_; });
    client_.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client_.hold = false;

    const int gate_requests = client_.requests["server.info"];
    REQUIRE(gate_requests == 1);
    tick_after(stall_limit() * 3);
    REQUIRE(client_.requests["server.info"] == gate_requests);
    REQUIRE(completions_ == 0);
}

TEST_CASE_METHOD(DiscoveryStallFixture,
                 "Discovery stall: a socket close ends the pass it interrupted",
                 "[discovery][discovery_stall]") {
    client_.discover_printer_real([this]() { ++completions_; });
    REQUIRE(client_.requests["printer.info"] == 1);

    // The next connection runs its own discovery from the open.
    MoonrakerClientTestAccess::fire_ws_close(client_);
    client_.hold = false;
    tick_after(stall_limit() * 3);
    REQUIRE(client_.requests["printer.info"] == 1);
    REQUIRE(completions_ == 0);
}
