// SPDX-License-Identifier: GPL-3.0-or-later
// The status this screen sends the HelixPrint plugin for companion displays: the
// v1 message, when it may be sent, and how often.

#include "../lvgl_test_fixture.h"
#include "companion_status_publisher.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "print_start_phase.h"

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
            nullptr, [this] { return inputs; }, [this] { return feature; },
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
                 "companion status: a new connection and a newly Ready feature resend",
                 "[companion_status]") {
    auto p = make();
    feature = PluginFeatureState::Absent;
    connect(p);
    p.evaluate(10000);
    CHECK(sent.empty());
    feature = PluginFeatureState::Ready;
    p.evaluate(10100);
    REQUIRE(sent.size() == 1);

    p.on_connection_state(ConnectionState::DISCONNECTED);
    p.on_connection_state(ConnectionState::CONNECTED);
    p.evaluate(10200);
    CHECK(sent.size() == 2);
}
