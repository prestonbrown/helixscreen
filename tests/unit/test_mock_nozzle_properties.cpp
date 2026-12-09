// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_mock_nozzle_properties.cpp
 * @brief A head's fitted nozzle, changed through the mock's U1 firmware
 *
 * The firmware answers printer.control.nozzle_properties inside a successful
 * reply, refusals included, so a change counts only when that reply says
 * success. These run the backend's real send path against the mock's copy of
 * the firmware's checks.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_harness.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/snapmaker_test_access.h"
#include "../test_helpers/update_queue_test_access.h"
#include "ams_backend_snapmaker.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_state.h"
#include "snapmaker_nozzle_properties.h"
#include "test_helpers/mock_client_subclass.h"

#include <any>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::MoonrakerClientMockTestAccess;
using nlohmann::json;
namespace nozzle = helix::snapmaker::nozzle;

namespace {

/// The mock, plus every nozzle_properties call sent through it.
struct RecordingClient : public helix::testing::MockClientSubclass {
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;
    std::vector<json> sent;

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == nozzle::kMethod) {
            sent.push_back(params);
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }
};

/// Sends @p params straight to the mock and returns its reply's result.
json send_to_mock(MoonrakerClientMock& client, const json& params) {
    json result;
    bool answered = false;
    client.send_jsonrpc(
        nozzle::kMethod, params,
        [&](const json& r) {
            answered = true;
            result = r.value("result", json());
        },
        [&](const MoonrakerError&) { answered = true; });
    REQUIRE(answered);
    return result;
}

struct NozzleFixture : public LVGLTestFixture {
    helix::testing::ShutdownFirst<RecordingClient> client{
        MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<helix::AmsBackendSnapmaker> backend;
    int state_changes = 0;
    helix::LogCapture logs;

    NozzleFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        backend = std::make_unique<helix::AmsBackendSnapmaker>(api.get(), &client);
        // The heads report their nozzles, as the objects query does.
        json frame = json::object();
        for (int h = 0; h < 4; ++h) {
            const auto [diameter, type] = client.impl().nozzle_properties(h);
            frame[h == 0 ? std::string("extruder") : "extruder" + std::to_string(h)] = {
                {"nozzle_diameter", diameter}, {"nozzle_volume_type", type}};
        }
        REQUIRE(backend->start().success());
        helix::test::fire_status(client, frame);
        drain();
        backend->set_event_callback([this](const std::string& ev, const std::string&) {
            if (ev == helix::AmsBackend::EVENT_STATE_CHANGED) {
                ++state_changes;
            }
        });
    }
    ~NozzleFixture() override {
        drain();
        backend.reset();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// A change to head @p head's diameter and/or flow type, built the way the
    /// toolhead settings overlay builds it, from the head's current report.
    helix::AmsError change(int head, std::optional<double> mm,
                           std::optional<std::string> volume_type = std::nullopt,
                           helix::AmsBackend::DeviceActionDone on_done = nullptr) {
        const auto [diameter, type] = client.impl().nozzle_properties(head);
        nozzle::Nozzle wanted;
        wanted.diameter = mm;
        wanted.volume_type = volume_type;
        const auto params = nozzle::change_params(head, {diameter, type}, wanted);
        REQUIRE(params.has_value());
        auto err = backend->change_nozzle(*params, std::move(on_done));
        drain();
        return err;
    }

    [[nodiscard]] int user_errors() const {
        return logs.count_containing("[USER] Nozzle not changed");
    }
};

} // namespace

TEST_CASE("mock: nozzle_properties keeps the firmware's checks", "[mock][snapmaker][nozzle]") {
    helix::testing::ShutdownFirst<RecordingClient> client{
        MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0};
    REQUIRE(client.impl().nozzle_properties(1) == std::make_pair(0.4, std::string("standard")));

    SECTION("a change is stored, reported and answered with success") {
        json pushed;
        client.register_notify_update([&pushed](const json& n) {
            if (n.contains("params") && n["params"].is_array() && !n["params"].empty()) {
                pushed = n["params"][0];
            }
        });
        CHECK(send_to_mock(client,
                           {{"extruder", 1}, {"diameter", 0.6}, {"volume_type", "high_flow"}}) ==
              json{{"state", "success"}});
        CHECK(client.impl().nozzle_properties(1) == std::make_pair(0.6, std::string("high_flow")));
        CHECK(pushed ==
              json{{"extruder1", {{"nozzle_diameter", 0.6}, {"nozzle_volume_type", "high_flow"}}}});
        // The other heads are untouched.
        CHECK(client.impl().nozzle_properties(0) == std::make_pair(0.4, std::string("standard")));
    }
    SECTION("refusals arrive inside a successful reply, with the firmware's words") {
        CHECK(send_to_mock(client, {{"diameter", 0.6}}) ==
              json{{"state", "error"}, {"message", "extruder must be specified!"}});
        CHECK(send_to_mock(client, {{"extruder", 4}, {"diameter", 0.6}}) ==
              json{{"state", "error"}, {"message", "extruder not found!"}});
        CHECK(send_to_mock(client, {{"extruder", 0}, {"diameter", 0.5}})["message"] ==
              "nozzle_diameter error: 0.5");
        CHECK(client.impl().nozzle_properties(0).first == 0.4);
    }
    SECTION("a call with no diameter is refused, even one that only changes the flow type") {
        const json reply = send_to_mock(client, {{"extruder", 1}, {"volume_type", "high_flow"}});
        CHECK(reply["state"] == "error");
        CHECK(reply["message"] ==
              "float() argument must be a string or a real number, not 'NoneType'");
        CHECK(client.impl().nozzle_properties(1).second == "standard");
    }
    SECTION("a bad flow type is refused after a good diameter is already set") {
        CHECK(send_to_mock(
                  client, {{"extruder", 2}, {"diameter", 0.8}, {"volume_type", "fast"}})["state"] ==
              "error");
        CHECK(client.impl().nozzle_properties(2) == std::make_pair(0.8, std::string("standard")));
    }
    SECTION("nothing changes while printing or paused") {
        for (int print_state : {1, 2}) {
            MoonrakerClientMockTestAccess::set_print_state(client, print_state);
            CHECK(send_to_mock(client, {{"extruder", 0}, {"diameter", 0.6}}) ==
                  json{{"state", "error"},
                       {"message", "Cannot change nozzle properties during printing!"}});
        }
        CHECK(client.impl().nozzle_properties(0).first == 0.4);
        MoonrakerClientMockTestAccess::set_print_state(client, 3);
        CHECK(send_to_mock(client, {{"extruder", 0}, {"diameter", 0.6}})["state"] == "success");
    }
    SECTION("the objects query reports the stored nozzle") {
        send_to_mock(client, {{"extruder", 3}, {"diameter", 0.4}, {"volume_type", "high_flow"}});
        json status;
        client.send_jsonrpc(
            "printer.objects.query", json{{"objects", {{"extruder3", nullptr}}}},
            [&status](const json& r) { status = r["result"]["status"]; },
            [](const MoonrakerError&) {});
        REQUIRE(status.contains("extruder3"));
        CHECK(status["extruder3"]["nozzle_diameter"] == 0.4);
        CHECK(status["extruder3"]["nozzle_volume_type"] == "high_flow");
    }
    SECTION("the subscription snapshot reports the stored nozzle") {
        send_to_mock(client, {{"extruder", 2}, {"diameter", 0.6}});
        json status;
        client.send_jsonrpc(
            "printer.objects.subscribe",
            json{{"objects", {{"extruder", nullptr}, {"extruder2", nullptr}}}},
            [&status](const json& r) { status = r["result"]["status"]; },
            [](const MoonrakerError&) {});
        REQUIRE(status.contains("extruder2"));
        CHECK(status["extruder2"]["nozzle_diameter"] == 0.6);
        CHECK(status["extruder2"]["nozzle_volume_type"] == "standard");
        CHECK(status["extruder"]["nozzle_diameter"] == 0.4);
    }
}

TEST_CASE("mock: other printers have no nozzle_properties endpoint", "[mock][nozzle]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24, 100.0};
    bool failed = false;
    client.send_jsonrpc(
        nozzle::kMethod, json{{"extruder", 0}, {"diameter", 0.6}}, [](const json&) {},
        [&failed](const MoonrakerError&) { failed = true; });
    CHECK(failed);
}

TEST_CASE_METHOD(NozzleFixture, "a flow pick names the head's diameter and the head follows",
                 "[mock][snapmaker][nozzle]") {
    REQUIRE(change(2, std::nullopt, "high_flow").success());
    REQUIRE(client.sent.size() == 1);
    CHECK(client.sent[0] == json{{"extruder", 2}, {"diameter", 0.4}, {"volume_type", "high_flow"}});
    CHECK(client.impl().nozzle_properties(2) == std::make_pair(0.4, std::string("high_flow")));
    CHECK(user_errors() == 0);
    // The backend reports a failure itself, so the client's own error toast is off.
    CHECK(client.last_send_silent());
}

TEST_CASE_METHOD(NozzleFixture, "a tracked change ends when the firmware has answered",
                 "[mock][snapmaker][nozzle]") {
    int done = 0;
    helix::AmsError result;
    auto on_done = [&](const helix::AmsError& r) {
        ++done;
        result = r;
    };
    const auto run = [&](int head, double mm) {
        const auto [diameter, type] = client.impl().nozzle_properties(head);
        nozzle::Nozzle wanted;
        wanted.diameter = mm;
        const auto params = nozzle::change_params(head, {diameter, type}, wanted);
        REQUIRE(params.has_value());
        return backend->change_nozzle(*params, on_done);
    };

    SECTION("accepted") {
        REQUIRE(run(1, 0.6).success());
        CHECK(done == 0);
        drain();
        CHECK(done == 1);
        CHECK(result.success());
    }
    SECTION("refused: the caller gets the firmware's words and shows them") {
        MoonrakerClientMockTestAccess::set_print_state(client, 1);
        const int before = state_changes;
        REQUIRE(run(1, 0.6).success());
        CHECK(done == 0);
        drain();
        CHECK(done == 1);
        CHECK_FALSE(result.success());
        CHECK(result.user_msg.find("Cannot change nozzle properties during printing!") !=
              std::string::npos);
        CHECK(result.user_msg.find("Nozzle not changed") != std::string::npos);
        // The firmware's words are the whole story: no "check the console" tail.
        CHECK(result.suggestion.empty());
        CHECK(user_errors() == 0);
        CHECK(state_changes > before);
    }
    SECTION("no answer is reported as a timeout, not as a refusal") {
        client.fail_next(nozzle::kMethod,
                         MoonrakerError::timeout(nozzle::kMethod, nozzle::kTimeoutMs));
        REQUIRE(run(1, 0.6).success());
        drain();
        CHECK(done == 1);
        CHECK(result.result == helix::AmsResult::TIMEOUT);
    }
    SECTION("a head the firmware does not have is refused without a send") {
        CHECK_FALSE(
            backend->change_nozzle(json{{"extruder", 9}, {"diameter", 0.6}}, on_done).success());
        drain();
        CHECK(done == 0);
        CHECK(client.sent.empty());
    }
}

TEST_CASE_METHOD(NozzleFixture, "a head takes one nozzle change at a time",
                 "[mock][snapmaker][nozzle]") {
    client.defer_next(nozzle::kMethod);
    REQUIRE(change(2, std::nullopt, "high_flow").success());
    REQUIRE(client.sent.size() == 1);

    // Until the firmware answers, the head takes nothing and another head does.
    const json again{{"extruder", 2}, {"diameter", 0.6}};
    CHECK_FALSE(backend->change_nozzle(again, nullptr).success());
    CHECK(client.sent.size() == 1);

    SECTION("accepted: the head takes the next change") {
        MoonrakerClientMockTestAccess::set_method_handler(
            client, nozzle::kMethod,
            [](MoonrakerClientMock*, const json&, helix::SharedCallback<void(const json&)> ok,
               helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
                if (ok) {
                    ok(json{{"result", {{"state", "success"}}}});
                }
                return true;
            });
        client.fire_deferred(nozzle::kMethod);
        drain();
        CHECK(backend->change_nozzle(again, nullptr).success());
        REQUIRE(client.sent.size() == 2);
    }
    SECTION("refused: the head takes the next change, and the report stands") {
        client.fire_deferred_error(nozzle::kMethod, MoonrakerError::unknown("no"));
        drain();
        CHECK(client.impl().nozzle_properties(2).second == "standard");
        CHECK(backend->change_nozzle(again, nullptr).success());
    }
}

TEST_CASE_METHOD(NozzleFixture, "a change the head did not take tells the user",
                 "[mock][snapmaker][nozzle]") {
    const char* why = nullptr;
    SECTION("a refusal inside a successful reply") {
        // The backend has not seen the print start; the firmware has.
        MoonrakerClientMockTestAccess::set_print_state(client, 1);
        why = "Cannot change nozzle properties during printing!";
    }
    SECTION("a reply that says neither success nor error") {
        MoonrakerClientMockTestAccess::set_method_handler(
            client, nozzle::kMethod,
            [](MoonrakerClientMock*, const json&, helix::SharedCallback<void(const json&)> ok,
               helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
                if (ok) {
                    ok(json{{"result", "ok"}});
                }
                return true;
            });
        why = "the printer did not confirm it";
    }
    SECTION("a failed send") {
        client.fail_next(nozzle::kMethod, MoonrakerError::unknown("link dropped"));
        why = "link dropped";
    }
    const int before = state_changes;
    REQUIRE(change(1, 0.6).success());
    CHECK(client.impl().nozzle_properties(1).first == 0.4);
    CHECK(user_errors() == 1);
    CHECK(logs.count_containing(why) >= 1);
    CHECK(state_changes > before);
}
