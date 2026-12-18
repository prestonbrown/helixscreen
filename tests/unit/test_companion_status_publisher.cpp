// SPDX-License-Identifier: GPL-3.0-or-later
// The status this screen sends the HelixPrint plugin for companion displays: the
// v1 message, when it may be sent, and how often.

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "companion_status_publisher.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "print_start_phase.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

CompanionStatusInputs printing_inputs() {
    CompanionStatusInputs in;
    in.phase = static_cast<int>(PrintStartPhase::HEATING_BED);
    in.phase_progress = 40;
    in.phase_message = "Heating bed";
    in.preprint_remaining_s = 90;
    in.progress = 12;
    in.time_left_s = 3600;
    in.layer = 3;
    in.layers = 200;
    in.active = true;
    return in;
}

struct PublisherFixture : LVGLTestFixture {
    CompanionStatusPublisher make() {
        return CompanionStatusPublisher(
            nullptr, [this] { return inputs; },
            [this] { return CompanionFeatureProbe{{feature, probe_seq}}; },
            [this](const json& status, std::function<void()> on_failure) {
                sent.push_back(status);
                failure = std::move(on_failure);
            });
    }
    void connect(CompanionStatusPublisher& p) {
        p.on_connection_state(ConnectionState::CONNECTED);
    }
    CompanionStatusInputs inputs = printing_inputs();
    PluginFeatureState feature = PluginFeatureState::Ready;
    int probe_seq = 1;
    std::vector<json> sent;
    std::function<void()> failure;
};

} // namespace

TEST_CASE("companion status: the message carries v1's keys and values", "[companion_status]") {
    const json message = companion_status_message(printing_inputs());
    CHECK(message == json{{"version", 1},
                          {"phase", "HEATING_BED"},
                          {"phase_progress", 40},
                          {"phase_message", "Heating bed"},
                          {"preprint_remaining_s", 90},
                          {"progress", 12},
                          {"eta_s", 3600},
                          {"layer", 3},
                          {"layers", 200}});
}

TEST_CASE("companion status: unknown values are null and idle has no phase", "[companion_status]") {
    CompanionStatusInputs in;
    const json message = companion_status_message(in);
    CHECK(message["phase"].is_null());
    CHECK(message["preprint_remaining_s"].is_null());
    CHECK(message["eta_s"].is_null());
    CHECK(message["layers"].is_null());
    CHECK(message["layer"].is_null());
    CHECK(message["phase_message"] == "");

    in.layers = 120;
    in.layer = 0;
    CHECK(companion_status_message(in)["layer"] == 0);
}

TEST_CASE("companion status: percentages stay in 0-100", "[companion_status]") {
    CompanionStatusInputs in;
    in.progress = 140;
    in.phase_progress = -5;
    const json message = companion_status_message(in);
    CHECK(message["progress"] == 100);
    CHECK(message["phase_progress"] == 0);
}

TEST_CASE("companion status: sent only while connected to a Ready feature", "[companion_status]") {
    CHECK(companion_status_may_send(PluginFeatureState::Ready, true));
    CHECK_FALSE(companion_status_may_send(PluginFeatureState::Ready, false));
    CHECK_FALSE(companion_status_may_send(PluginFeatureState::Disabled, true));
    CHECK_FALSE(companion_status_may_send(PluginFeatureState::Absent, true));
}

TEST_CASE("companion status: the pacer sends the first status, then a change after a second",
          "[companion_status]") {
    CompanionStatusPacer pacer;
    CHECK(pacer.due(5000, false, false));
    pacer.sent(5000);
    CHECK_FALSE(pacer.due(5000, true, false));
    CHECK_FALSE(pacer.due(5999, true, false));
    CHECK(pacer.due(6000, true, false));
    CHECK_FALSE(pacer.due(9000, false, false));
}

TEST_CASE("companion status: the pacer repeats an unchanged status only while active",
          "[companion_status]") {
    CompanionStatusPacer pacer;
    pacer.sent(1000);
    CHECK_FALSE(pacer.due(15999, false, true));
    CHECK(pacer.due(16000, false, true));
    CHECK_FALSE(pacer.due(60000, false, false));
}

TEST_CASE("companion status: the pacer survives a wrapped tick", "[companion_status]") {
    CompanionStatusPacer pacer;
    pacer.sent(0xFFFFFF00u);
    CHECK_FALSE(pacer.due(0x100u, true, false));
    CHECK(pacer.due(0x400u, true, false));
}

TEST_CASE_METHOD(PublisherFixture, "companion status: nothing is sent before the connection",
                 "[companion_status]") {
    auto p = make();
    p.evaluate(1000);
    CHECK(sent.empty());
}

TEST_CASE_METHOD(PublisherFixture, "companion status: a connected Ready feature gets the status",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(1000);
    REQUIRE(sent.size() == 1);
    CHECK(sent.back() == companion_status_message(inputs));
}

TEST_CASE_METHOD(PublisherFixture,
                 "companion status: a phase message cut inside a UTF-8 character is still sent",
                 "[companion_status]") {
    // The print state keeps the message in a 64-byte buffer, so a long one ends
    // in the first byte of a two-byte character.
    inputs.phase_message = std::string(62, 'a') + "\xC3";
    auto p = make();
    connect(p);
    REQUIRE_NOTHROW(p.evaluate(1000));
    REQUIRE(sent.size() == 1);
    // Compared as a string: printing the json value would dump() it, and dump()
    // throws on the incomplete character.
    CHECK(sent.back()["phase_message"].get<std::string>() == inputs.phase_message);
}

TEST_CASE_METHOD(PublisherFixture, "companion status: a feature that is not Ready gets nothing",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    for (PluginFeatureState state : {PluginFeatureState::Absent, PluginFeatureState::Disabled}) {
        feature = state;
        p.evaluate(1000);
        p.evaluate(100000);
    }
    CHECK(sent.empty());
}

TEST_CASE_METHOD(PublisherFixture, "companion status: changes are coalesced to one per second",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(10000);
    const size_t base = sent.size();
    inputs.progress = 13;
    p.evaluate(10300);
    inputs.progress = 14;
    p.evaluate(10600);
    CHECK(sent.size() == base);
    p.evaluate(11000);
    REQUIRE(sent.size() == base + 1);
    CHECK(sent.back()["progress"] == 14);
}

TEST_CASE_METHOD(PublisherFixture,
                 "companion status: an unchanged status repeats every 15 s while active",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(10000);
    const size_t base = sent.size();
    p.evaluate(20000);
    CHECK(sent.size() == base);
    p.evaluate(25000);
    CHECK(sent.size() == base + 1);

    inputs.active = false;
    p.evaluate(60000);
    CHECK(sent.size() == base + 1);
}

TEST_CASE_METHOD(PublisherFixture, "companion status: PRINT_START resetting sends an idle phase",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(10000);
    const size_t base = sent.size();
    inputs = CompanionStatusInputs{};
    p.evaluate(11000);
    REQUIRE(sent.size() == base + 1);
    CHECK(sent.back()["phase"].is_null());
}

TEST_CASE_METHOD(PublisherFixture, "companion status: a failed send is tried again",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(10000);
    const size_t base = sent.size();
    REQUIRE(failure);
    failure();
    // The failure reaches the publisher through a deferred hop.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    p.evaluate(11000);
    CHECK(sent.size() == base + 1);
}

TEST_CASE_METHOD(PublisherFixture,
                 "companion status: a feature that turns Ready again is sent at once",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(10000);
    REQUIRE(sent.size() == 1);

    feature = PluginFeatureState::Absent;
    p.evaluate(10100);
    feature = PluginFeatureState::Ready;
    p.evaluate(10200);
    CHECK(sent.size() == 2);
}

TEST_CASE_METHOD(PublisherFixture,
                 "companion status: a Ready left from the last connection waits for a new probe",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(10000);
    REQUIRE(sent.size() == 1);

    p.on_connection_state(ConnectionState::DISCONNECTED);
    p.on_connection_state(ConnectionState::CONNECTED);
    // The client reconnected by itself: its own counter does not move.
    p.evaluate(20000);
    CHECK(sent.size() == 1);

    probe_seq = 2; // discovery probed the plugin again
    p.evaluate(20100);
    CHECK(sent.size() == 2);
}

TEST_CASE_METHOD(PublisherFixture, "companion status: each new probe sends the status again",
                 "[companion_status]") {
    auto p = make();
    connect(p);
    p.evaluate(10000);
    REQUIRE(sent.size() == 1);
    probe_seq = 2;
    p.evaluate(10100);
    CHECK(sent.size() == 2);
}

namespace {

/// The publisher started on the app's subjects, driven by LVGL's own timer.
struct StartedPublisherFixture : LVGLUITestFixture {
    StartedPublisherFixture() {
        state().set_printer_connection_state(static_cast<int>(ConnectionState::DISCONNECTED), "");
        drain();
        publisher.start();
        drain();
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void connect() {
        state().set_printer_connection_state(static_cast<int>(ConnectionState::CONNECTED), "Ready");
        drain();
    }
    /// Connected, and the plugin probed since.
    void connect_and_probe() {
        connect();
        ++probe_seq;
        lv_tick_inc(1000);
        lv_timer_handler();
    }
    CompanionStatusInputs inputs = printing_inputs();
    int probe_seq = 0;
    std::vector<json> sent;
    CompanionStatusPublisher publisher{
        nullptr, [this] { return inputs; },
        // Before the first probe the plugin's features are unknown.
        [this] {
            return CompanionFeatureProbe{
                {probe_seq > 0 ? PluginFeatureState::Ready : PluginFeatureState::Absent,
                 probe_seq}};
        },
        [this](const json& status, std::function<void()>) { sent.push_back(status); }};
};

} // namespace

TEST_CASE_METHOD(
    StartedPublisherFixture,
    "companion status: a print with unchanged figures is repeated every 15 s by the timer",
    "[companion_status]") {
    connect_and_probe();
    REQUIRE(sent.size() == 1);

    lv_tick_inc(5000);
    lv_timer_handler();
    CHECK(sent.size() == 1);

    lv_tick_inc(10500);
    lv_timer_handler();
    CHECK(sent.size() == 2);
    CHECK(sent.back() == sent.front());

    inputs.active = false;
    lv_tick_inc(40000);
    lv_timer_handler();
    CHECK(sent.size() == 2);
}

TEST_CASE_METHOD(StartedPublisherFixture,
                 "companion status: a probe delivered before CONNECTED still counts",
                 "[companion_status]") {
    // Discovery's answer reaches the UI before the connection state does.
    probe_seq = 1;
    lv_tick_inc(1000);
    lv_timer_handler();
    CHECK(sent.empty());

    connect();
    REQUIRE(sent.size() == 1);
}

TEST_CASE_METHOD(StartedPublisherFixture,
                 "companion status: an automatic reconnect waits for a fresh probe",
                 "[companion_status]") {
    connect_and_probe();
    REQUIRE(sent.size() == 1);

    // libhv reconnects by itself after a Moonraker restart; no probe has run since.
    state().set_printer_connection_state(static_cast<int>(ConnectionState::DISCONNECTED), "");
    drain();
    connect();
    lv_tick_inc(2000);
    lv_timer_handler();
    CHECK(sent.size() == 1);

    probe_seq = 2;
    lv_tick_inc(2000);
    lv_timer_handler();
    CHECK(sent.size() == 2);
}

TEST_CASE("companion status: the mock plugin keeps the status and broadcasts a change",
          "[companion_status]") {
    helix::ScopedEnv plugin{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    std::vector<json> broadcasts;
    client.register_method_callback("notify_helix_companion_status", "test", [&](const json& msg) {
        broadcasts.push_back(msg["params"][0]);
    });
    const auto call = [&](const json& params) {
        json result;
        client.send_jsonrpc(
            kCompanionStatusMethod, params,
            [&](const json& r) { result = r.value("result", json()); },
            [](const MoonrakerError&) {});
        return result;
    };

    CHECK(call(json::object()) == json{{"status", nullptr}});
    const json status = companion_status_message(printing_inputs());
    CHECK(call({{"status", status}}) == json{{"status", status}});
    CHECK(call({{"status", status}}) == json{{"status", status}});
    CHECK(call(json::object()) == json{{"status", status}});
    CHECK(broadcasts == std::vector<json>{status});
}

TEST_CASE("companion status: the mock plugin rebroadcasts after 10 s and reads null after 60 s",
          "[companion_status]") {
    helix::ScopedEnv plugin{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    double now = 100;
    client.companion_relay().clock = [&] { return now; };
    int broadcasts = 0;
    client.register_method_callback("notify_helix_companion_status", "test",
                                    [&](const json&) { ++broadcasts; });
    const json status = companion_status_message(printing_inputs());
    const auto post = [&] {
        client.send_jsonrpc(
            kCompanionStatusMethod, json{{"status", status}}, [](const json&) {},
            [](const MoonrakerError&) {});
    };
    const auto read = [&] {
        json result;
        client.send_jsonrpc(
            kCompanionStatusMethod, json::object(),
            [&](const json& r) { result = r.value("result", json()); },
            [](const MoonrakerError&) {});
        return result;
    };

    post();
    now += 9.5;
    post();
    CHECK(broadcasts == 1);
    now += 0.5;
    post();
    CHECK(broadcasts == 2);

    now += 60;
    CHECK(read() == json{{"status", status}});
    now += 0.5;
    CHECK(read() == json{{"status", nullptr}});
}

TEST_CASE("companion status: the mock plugin refuses a status the plugin refuses",
          "[companion_status]") {
    helix::ScopedEnv plugin{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    int broadcasts = 0;
    client.register_method_callback("notify_helix_companion_status", "test",
                                    [&](const json&) { ++broadcasts; });
    const auto refused = [&](const json& status) {
        bool failed = false;
        client.send_jsonrpc(
            kCompanionStatusMethod, json{{"status", status}}, [](const json&) {},
            [&](const MoonrakerError&) { failed = true; });
        return failed;
    };
    const json good = companion_status_message(printing_inputs());
    REQUIRE_FALSE(refused(good));

    json other_version = good;
    other_version["version"] = 2;
    json extra_key = good;
    extra_key["extra"] = 1;
    json missing_key = good;
    missing_key.erase("layers");
    json out_of_range = good;
    out_of_range["progress"] = 101;
    json null_not_allowed = good;
    null_not_allowed["phase_message"] = nullptr;
    json wrong_type = good;
    wrong_type["eta_s"] = 1.5;
    json too_large = good;
    too_large["phase_message"] = std::string(3000, 'a');

    CHECK(refused(json::array()));
    CHECK(refused(other_version));
    CHECK(refused(extra_key));
    CHECK(refused(missing_key));
    CHECK(refused(out_of_range));
    CHECK(refused(null_not_allowed));
    CHECK(refused(wrong_type));
    CHECK(refused(too_large));
    CHECK(broadcasts == 1);
}
