// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_mock_nozzle_properties.cpp
 * @brief The mock U1 firmware's per-head nozzle call, and the backend that sends it
 *
 * The firmware refuses inside a successful reply, checks in a fixed order, and
 * applies the diameter before it checks the flow type. The --test flow is worth
 * something only while the mock keeps those facts, so these run the production
 * backend against it end to end.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "ams_backend_snapmaker.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "snapmaker_nozzle_properties.h"
#include "test_helpers/mock_client_subclass.h"

#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using nlohmann::json;
using namespace helix;
using namespace helix::snapmaker::nozzle;

namespace {

/// The mock, plus every nozzle call sent through it, with the answer held back or
/// replaced on demand.
struct NozzleClient : public helix::testing::MockClientSubclass {
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;

    std::vector<json> sent;
    std::vector<bool> silent;
    bool hold_reply = false;
    std::optional<MoonrakerError> fail_next;
    /// The held calls' success continuations, in the order they were sent.
    std::vector<helix::SharedCallback<void(const json&)>> held_success;

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool is_silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == kMethod) {
            sent.push_back(params);
            silent.push_back(is_silent);
            if (hold_reply) {
                held_success.push_back(std::move(success_cb));
                return 0;
            }
            if (fail_next) {
                const MoonrakerError error = *fail_next;
                fail_next.reset();
                error_cb(error);
                return 0;
            }
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, is_silent,
                                                 intent);
    }
};

struct NozzleFixture : public LVGLTestFixture {
    helix::testing::ShutdownFirst<NozzleClient> client{
        MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0};
    AmsBackendSnapmaker backend{nullptr, &client};
    int state_changes = 0;

    NozzleFixture() {
        backend.set_event_callback([this](const std::string& event, const std::string&) {
            if (event == AmsBackend::EVENT_STATE_CHANGED) {
                ++state_changes;
            }
        });
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Asks head @p head for @p wanted, from what the mock's head holds now.
    AmsError change(int head, std::optional<double> diameter,
                    std::optional<std::string> volume_type, AmsBackend::DeviceActionDone on_done) {
        const auto [mm, type] = client.impl().fitted_nozzle(head);
        const auto params =
            change_params(head, Nozzle{mm, type}, Nozzle{diameter, std::move(volume_type)});
        REQUIRE(params.has_value());
        const AmsError sent = backend.change_nozzle(*params, std::move(on_done));
        drain();
        return sent;
    }
};

json status_of(MoonrakerClientMock& mock, const char* method, const json& objects) {
    json response;
    mock.send_jsonrpc(method, json{{"objects", objects}},
                      [&response](const json& r) { response = r; });
    REQUIRE(response.contains("result"));
    return response["result"]["status"];
}

} // namespace

TEST_CASE_METHOD(NozzleFixture, "mock: a head starts with a 0.4 mm standard nozzle",
                 "[mock][snapmaker][nozzle]") {
    for (int head = 0; head < 4; ++head) {
        CHECK(client.impl().fitted_nozzle(head) ==
              MoonrakerClientMock::Impl::FittedNozzle{0.4, "standard"});
    }
    CHECK(client.impl().fitted_nozzle(4) == MoonrakerClientMock::Impl::FittedNozzle{0.0, ""});
}

TEST_CASE_METHOD(NozzleFixture, "mock: a change is stored and announced on the head's own extruder",
                 "[mock][snapmaker][nozzle]") {
    std::mutex frames_mutex; // the mock may dispatch from its own thread
    std::vector<json> frames;
    client.register_method_callback("notify_status_update", "nozzle_test", [&](const json& n) {
        std::lock_guard<std::mutex> lock(frames_mutex);
        frames.push_back(n);
    });

    const json reply = client.impl().set_nozzle_properties(
        json{{"extruder", 1}, {"diameter", 0.6}, {"volume_type", "high_flow"}});
    CHECK(reply == json{{"state", "success"}});
    CHECK(client.impl().fitted_nozzle(1) ==
          MoonrakerClientMock::Impl::FittedNozzle{0.6, "high_flow"});
    CHECK(client.impl().fitted_nozzle(0) ==
          MoonrakerClientMock::Impl::FittedNozzle{0.4, "standard"});

    bool found = false;
    {
        std::lock_guard<std::mutex> lock(frames_mutex);
        for (const json& frame : frames) {
            const json& status = frame["params"][0];
            if (status.contains("extruder1")) {
                CHECK(status ==
                      json{{"extruder1",
                            {{"nozzle_diameter", 0.6}, {"nozzle_volume_type", "high_flow"}}}});
                found = true;
            }
        }
    }
    CHECK(found);
    client.unregister_method_callback("notify_status_update", "nozzle_test");
}

TEST_CASE_METHOD(NozzleFixture,
                 "mock: the firmware refuses inside a successful reply, in its order",
                 "[mock][snapmaker][nozzle]") {
    const auto refusal = [&](const json& params) {
        const json reply = client.impl().set_nozzle_properties(params);
        CHECK(reply["state"] == "error");
        return reply["message"].get<std::string>();
    };

    CHECK(refusal(json{{"diameter", 0.4}}) == "extruder must be specified!");
    CHECK(refusal(json{{"extruder", 1}, {"volume_type", "high_flow"}}) ==
          "float() argument must be a string or a real number, not 'NoneType'");
    CHECK(client.impl().fitted_nozzle(1).volume_type == "standard");
    CHECK(refusal(json{{"extruder", 4}, {"diameter", 0.4}}) == "extruder not found!");
    CHECK(refusal(json{{"extruder", 1}, {"diameter", 0.5}}) == "nozzle_diameter error: 0.5");
    CHECK(client.impl().fitted_nozzle(1).diameter_mm == 0.4);

    // The diameter is applied before the flow type is checked.
    CHECK(refusal(json{{"extruder", 2}, {"diameter", 0.8}, {"volume_type", "fast"}}) ==
          "nozzle_volume_type error: fast");
    CHECK(client.impl().fitted_nozzle(2) ==
          MoonrakerClientMock::Impl::FittedNozzle{0.8, "standard"});
}

TEST_CASE_METHOD(NozzleFixture,
                 "mock: a print in progress refuses a change, a finished one does not",
                 "[mock][snapmaker][nozzle]") {
    const json change = {{"extruder", 0}, {"diameter", 0.6}};
    for (const int state : {1, 2}) {
        CAPTURE(state);
        MoonrakerClientMockTestAccess::set_print_state(client, state);
        const json reply = client.impl().set_nozzle_properties(change);
        CHECK(reply == json{{"state", "error"},
                            {"message", "Cannot change nozzle properties during printing!"}});
        CHECK(client.impl().fitted_nozzle(0).diameter_mm == 0.4);
    }
    MoonrakerClientMockTestAccess::set_print_state(client, 3);
    CHECK(client.impl().set_nozzle_properties(change) == json{{"state", "success"}});
    CHECK(client.impl().fitted_nozzle(0).diameter_mm == 0.6);
}

TEST_CASE_METHOD(NozzleFixture,
                 "mock: a stored nozzle shows in an objects query and the subscribe snapshot",
                 "[mock][snapmaker][nozzle]") {
    REQUIRE(client.impl().set_nozzle_properties(
                json{{"extruder", 3}, {"diameter", 0.4}, {"volume_type", "high_flow"}}) ==
            json{{"state", "success"}});
    REQUIRE(client.impl().set_nozzle_properties(json{{"extruder", 2}, {"diameter", 0.6}}) ==
            json{{"state", "success"}});

    const json queried = status_of(client, "printer.objects.query", {{"extruder3", nullptr}});
    CHECK(queried["extruder3"]["nozzle_diameter"] == 0.4);
    CHECK(queried["extruder3"]["nozzle_volume_type"] == "high_flow");

    const json snapshot = status_of(client, "printer.objects.subscribe",
                                    {{"extruder", nullptr}, {"extruder2", nullptr}});
    CHECK(snapshot["extruder2"]["nozzle_diameter"] == 0.6);
    CHECK(snapshot["extruder2"]["nozzle_volume_type"] == "standard");
    CHECK(snapshot["extruder"]["nozzle_diameter"] == 0.4);
}

TEST_CASE("mock: another printer has no nozzle method", "[mock][snapmaker][nozzle]") {
    helix::testing::ShutdownFirst<NozzleClient> voron{MoonrakerClientMock::PrinterType::VORON_24,
                                                      100.0};
    bool failed = false;
    bool answered = false;
    voron.send_jsonrpc(
        kMethod, json{{"extruder", 0}, {"diameter", 0.6}}, [&](const json&) { answered = true; },
        [&](const MoonrakerError&) { failed = true; });
    CHECK(failed);
    CHECK_FALSE(answered);
}

TEST_CASE_METHOD(NozzleFixture, "backend: a flow pick sends the head's size and flow type, quietly",
                 "[mock][snapmaker][nozzle]") {
    helix::TextLogCapture log;
    CHECK(change(2, std::nullopt, std::string("high_flow"), nullptr).success());

    REQUIRE(client.sent.size() == 1);
    CHECK(client.sent[0] == json{{"extruder", 2}, {"diameter", 0.4}, {"volume_type", "high_flow"}});
    CHECK(client.silent[0]);
    CHECK(client.impl().fitted_nozzle(2) ==
          MoonrakerClientMock::Impl::FittedNozzle{0.4, "high_flow"});
    CHECK_FALSE(log.contains("[USER] Nozzle not changed"));
}

TEST_CASE_METHOD(NozzleFixture, "backend: the caller hears the answer once, after it arrives",
                 "[mock][snapmaker][nozzle]") {
    std::vector<AmsError> heard;
    const auto on_done = [&heard](const AmsError& e) { heard.push_back(e); };

    SECTION("accepted") {
        client.hold_reply = true;
        CHECK(change(0, 0.6, std::nullopt, on_done).success());
        CHECK(heard.empty());
        client.held_success.at(0)(json{{"result", {{"state", "success"}}}});
        drain();
        REQUIRE(heard.size() == 1);
        CHECK(heard[0].success());
    }
    SECTION("refused in the firmware's words, with no toast of its own") {
        helix::TextLogCapture log;
        const int before = state_changes;
        MoonrakerClientMockTestAccess::set_print_state(client, 1);
        CHECK(change(0, 0.6, std::nullopt, on_done).success());
        REQUIRE(heard.size() == 1);
        CHECK_FALSE(heard[0].success());
        CHECK(heard[0].user_msg.find("Nozzle not changed") != std::string::npos);
        CHECK(heard[0].user_msg.find("Cannot change nozzle properties during printing!") !=
              std::string::npos);
        CHECK(heard[0].suggestion.empty());
        CHECK_FALSE(log.contains("[USER]"));
        CHECK(state_changes > before);
        CHECK(client.impl().fitted_nozzle(0).diameter_mm == 0.4);
    }
    SECTION("no answer is a timeout, not a refusal") {
        client.fail_next = MoonrakerError::timeout(kMethod, kTimeoutMs);
        CHECK(change(0, 0.6, std::nullopt, on_done).success());
        REQUIRE(heard.size() == 1);
        CHECK(heard[0].result == AmsResult::TIMEOUT);
    }
    SECTION("a head the printer does not have is refused without a send") {
        const AmsError sent =
            backend.change_nozzle(json{{"extruder", 9}, {"diameter", 0.6}}, on_done);
        CHECK_FALSE(sent.success());
        CHECK(client.sent.empty());
        CHECK(heard.empty());
    }
}

TEST_CASE_METHOD(NozzleFixture, "backend: one change at a time on a head, other heads free",
                 "[mock][snapmaker][nozzle]") {
    client.hold_reply = true;
    REQUIRE(change(1, 0.6, std::nullopt, nullptr).success());
    REQUIRE(client.sent.size() == 1);

    const json again = {{"extruder", 1}, {"diameter", 0.8}};
    CHECK_FALSE(backend.change_nozzle(again, nullptr).success());
    CHECK(client.sent.size() == 1);

    CHECK(backend.change_nozzle(json{{"extruder", 2}, {"diameter", 0.8}}, nullptr).success());
    CHECK(client.sent.size() == 2);

    // An answer, accepted or not, frees the head.
    client.held_success.at(0)(json{{"result", {{"state", "error"}, {"message", "no"}}}});
    drain();
    client.hold_reply = false;
    CHECK(backend.change_nozzle(again, nullptr).success());
    drain();
    CHECK(client.impl().fitted_nozzle(1).diameter_mm == 0.8);
}

TEST_CASE_METHOD(NozzleFixture, "backend: with no caller to tell, a failure is shown once",
                 "[mock][snapmaker][nozzle]") {
    SECTION("a refusal inside a successful reply") {
        helix::TextLogCapture log;
        MoonrakerClientMockTestAccess::set_print_state(client, 2);
        CHECK(change(0, 0.6, std::nullopt, nullptr).success());
        CHECK(log.contains("[USER] Nozzle not changed: Cannot change nozzle properties during "
                           "printing!"));
        CHECK(client.impl().fitted_nozzle(0).diameter_mm == 0.4);
    }
    SECTION("a reply that is not the firmware's shape") {
        helix::TextLogCapture log;
        client.hold_reply = true;
        CHECK(change(0, 0.6, std::nullopt, nullptr).success());
        client.held_success.at(0)(json{{"result", "ok"}});
        drain();
        CHECK(log.contains("the printer did not confirm it"));
    }
    SECTION("a failed send") {
        helix::TextLogCapture log;
        MoonrakerError error;
        error.type = MoonrakerErrorType::UNKNOWN;
        error.message = "link dropped";
        client.fail_next = error;
        CHECK(change(0, 0.6, std::nullopt, nullptr).success());
        CHECK(log.contains("[USER] Nozzle not changed: link dropped"));
    }
}
