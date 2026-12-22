// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// After notify_klippy_disconnected the client polls printer.info until Klippy
// settles, because Moonraker announces a successful start but never a failed
// one: the poll is how a startup error reaches the klippy state.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "test_helpers/mock_client_subclass.h"

#include <chrono>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Answers printer.info from a scripted result and counts the requests; every
/// other method goes to the mock as usual.
class PrinterInfoClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb,
                 uint32_t timeout_ms = 0, bool silent = false,
                 std::optional<rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method != "printer.info") {
            return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                     std::move(error_cb), timeout_ms, silent,
                                                     intent);
        }
        ++info_requests;
        if (hold) {
            held = std::move(success_cb);
        } else if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", info}});
        }
        return 1;
    }

    /// Answer the held request now, with whatever `info` says by then.
    void answer_held() {
        auto cb = std::move(held);
        held = nullptr;
        cb(json{{"jsonrpc", "2.0"}, {"result", info}});
    }

    json info = {{"state", "startup"}, {"state_message", "Printer is starting up"}};
    int info_requests = 0;
    /// Keep the next printer.info's callback in `held` instead of answering it.
    bool hold = false;
    helix::SharedCallback<void(const json&)> held;
};

std::string klippy_notification(const char* method) {
    return json{{"jsonrpc", "2.0"}, {"method", method}, {"params", json::array()}}.dump();
}

const char* const kKey298 = "Internal error during connect: !{\"code\": \"key298\", \"msg\": "
                            "\"Can not update MCU rpi config as it is shutdown\"}";

class KlippyPollFixture : public LVGLTestFixture {
  public:
    KlippyPollFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        get_printer_state().init_subjects(false);
    }

    ~KlippyPollFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    KlippyState klippy_state() {
        return static_cast<KlippyState>(
            lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()));
    }

    void disconnect_klippy() {
        client_.on_ws_message(klippy_notification("notify_klippy_disconnected"));
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(klippy_state() == KlippyState::SHUTDOWN);
    }

    void tick() {
        MoonrakerClientTestAccess::health_tick(client_);
        helix::ui::UpdateQueue::instance().drain();
    }

    helix::testing::ShutdownFirst<PrinterInfoClient> client_;
};

} // namespace

TEST_CASE_METHOD(KlippyPollFixture, "Klippy poll: a startup error after disconnect reaches ERROR",
                 "[klippy][klippy_poll]") {
    disconnect_klippy();
    REQUIRE(MoonrakerClientTestAccess::klippy_state_polling(client_));

    // Still on its way: nothing applied, the poll carries on.
    client_.info = {{"state", "disconnected"}, {"state_message", ""}};
    tick();
    client_.info = {{"state", "startup"}, {"state_message", "Printer is starting up"}};
    tick();
    REQUIRE(klippy_state() == KlippyState::SHUTDOWN);
    REQUIRE(MoonrakerClientTestAccess::klippy_state_polling(client_));

    client_.info = {{"state", "error"}, {"state_message", kKey298}};
    tick();

    REQUIRE(klippy_state() == KlippyState::ERROR);
    REQUIRE(get_printer_state().network_state().get_klippy_fault_message() == kKey298);
    REQUIRE(client_.info_requests == 3);

    // Settled: the next tick asks nothing.
    REQUIRE_FALSE(MoonrakerClientTestAccess::klippy_state_polling(client_));
    tick();
    REQUIRE(client_.info_requests == 3);
}

TEST_CASE_METHOD(KlippyPollFixture,
                 "Klippy poll: only after a disconnect, until ready, without rediscovering",
                 "[klippy][klippy_poll][discovery]") {
    int discoveries = 0;
    client_.add_connected_observer("test_no_rerun", [&] { ++discoveries; });
    discoveries = 0;
    REQUIRE_FALSE(MoonrakerClientTestAccess::klippy_state_polling(client_));
    tick();
    REQUIRE(client_.info_requests == 0);

    disconnect_klippy();
    client_.info = {{"state", "ready"}, {"state_message", "Printer is ready"}};
    tick();
    REQUIRE(klippy_state() == KlippyState::READY);
    REQUIRE_FALSE(MoonrakerClientTestAccess::klippy_state_polling(client_));
    tick();
    CHECK(client_.info_requests == 1);
    CHECK(discoveries == 0); // no discovery asked for the poll, so the notification reruns it
    client_.remove_connected_observer("test_no_rerun");
}

TEST_CASE_METHOD(KlippyPollFixture, "Klippy poll: whatever ends the poll drops an answer still out",
                 "[klippy][klippy_poll]") {
    enum class End { Ready, SocketClose, Disconnect };
    const End end = GENERATE(End::Ready, End::SocketClose, End::Disconnect);
    CAPTURE(static_cast<int>(end));
    disconnect_klippy();
    client_.hold = true;
    tick();
    REQUIRE(client_.held);

    if (end == End::Ready) {
        client_.on_ws_message(klippy_notification("notify_klippy_ready"));
    } else if (end == End::SocketClose) {
        MoonrakerClientTestAccess::fire_ws_close(client_);
    } else {
        client_.MoonrakerClient::disconnect(); // the real client's, not the mock's simulation
    }
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(MoonrakerClientTestAccess::klippy_state_polling(client_));
    const KlippyState ended_at = klippy_state();
    REQUIRE(ended_at != KlippyState::ERROR);
    if (end == End::Ready)
        REQUIRE(ended_at == KlippyState::READY);

    client_.info = {{"state", "error"}, {"state_message", kKey298}};
    client_.answer_held();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(klippy_state() == ended_at);
    client_.hold = false;
    tick();
    CHECK(client_.info_requests == 1);
}

TEST_CASE_METHOD(KlippyPollFixture,
                 "Klippy poll: a discovery deferred after notify_klippy_ready runs once settled",
                 "[klippy][klippy_poll][discovery]") {
    // A printer discovered before a FIRMWARE_RESTART is one the socket already completed.
    const bool discovered_before = GENERATE(false, true);
    CAPTURE(discovered_before);
    if (discovered_before) {
        bool completed = false;
        client_.MoonrakerClient::discover_printer([&completed] { completed = true; },
                                                  [](const std::string&) {});
        REQUIRE(completed);
    }
    int discoveries = 0;
    client_.add_connected_observer("test_deferred_discovery", [&] {
        ++discoveries;
        // What the discovery gate does while server.info still answers "startup".
        if (discoveries == 1) {
            client_.poll_klippy_state_until_settled();
        }
    });
    discoveries = 0;

    client_.on_ws_message(klippy_notification("notify_klippy_ready"));
    REQUIRE(discoveries == 1);
    tick();
    CHECK(discoveries == 1); // still "startup"

    SECTION("ready reruns it, once") {
        client_.info = {{"state", "ready"}, {"state_message", "Printer is ready"}};
        tick();
        CHECK(discoveries == 2);
        tick();
        CHECK(discoveries == 2);
    }
    SECTION("an error does not: the gate would refuse it again") {
        client_.info = {{"state", "error"}, {"state_message", kKey298}};
        tick();
        tick();
        CHECK(discoveries == 1);
    }
    SECTION("a socket close before the rerun cancels it") {
        client_.hold = true;
        tick();
        client_.info = {{"state", "ready"}, {"state_message", "Printer is ready"}};
        client_.answer_held();
        MoonrakerClientTestAccess::fire_ws_close(client_);
        tick();
        CHECK(discoveries == 1);
    }
    client_.remove_connected_observer("test_deferred_discovery");
}

TEST_CASE_METHOD(KlippyPollFixture, "Klippy poll: it gives up after its bound",
                 "[klippy][klippy_poll]") {
    disconnect_klippy();
    tick();
    REQUIRE(client_.info_requests == 1);
    REQUIRE(MoonrakerClientTestAccess::klippy_state_polling(client_));

    MoonrakerClientTestAccess::age_klippy_state_poll(client_, std::chrono::seconds(121));
    tick();

    REQUIRE_FALSE(MoonrakerClientTestAccess::klippy_state_polling(client_));
    REQUIRE(client_.info_requests == 1);
    tick();
    REQUIRE(client_.info_requests == 1);
}
