// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_network_settings.h"

#include "../lvgl_test_fixture.h"
#include "network_tester.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using State = NetworkTester::TestState;
using helix::StepState;

namespace {

struct Run {
    NetworkTester::TestResult result;
    std::vector<State> states;
    std::vector<std::string> pinged;
};

using Reply = NetworkTester::PingReply;
using Hosts = std::vector<std::string>;

/// Runs the sequence where only `answers` reply: to ping, or over TCP when ping cannot run.
Run run(const std::string& gateway, Hosts answers, bool can_ping = true, Hosts refuses = {}) {
    Run r;
    auto in = [](const Hosts& hosts, const std::string& host) {
        return std::find(hosts.begin(), hosts.end(), host) != hosts.end();
    };
    NetworkTester::Probes probes{
        [gateway] { return gateway; },
        [&](const std::string& host, int) {
            r.pinged.push_back(host);
            if (!can_ping)
                return Reply::COULD_NOT_PING;
            return in(answers, host) ? Reply::ANSWERED : Reply::NO_ANSWER;
        },
        [&](const std::string& host, uint16_t) -> std::optional<helix::ConnectFailureKind> {
            if (in(answers, host))
                return std::nullopt;
            return in(refuses, host) ? helix::ConnectFailureKind::Refused
                                     : helix::ConnectFailureKind::Timeout;
        }};
    std::atomic<bool> cancelled{false};
    r.result = NetworkTester::run_sequence(
        probes, [&r](State s, const NetworkTester::TestResult&) { r.states.push_back(s); },
        cancelled);
    return r;
}

} // namespace

TEST_CASE("network tester: which hosts answer decides how the test ends",
          "[network][network_tester]") {
    struct Row {
        const char* name;
        const char* gateway;
        std::vector<std::string> answers;
        std::vector<std::string> pinged;
        State end;
        bool warns;
        const char* error;
        bool can_ping = true;
        Hosts refuses = {};
    };
    const Row rows[] = {
        {"a gateway that drops ping",
         "192.168.1.1",
         {"8.8.8.8"},
         {"192.168.1.1", "8.8.8.8"},
         State::COMPLETED,
         true,
         ""},
        {"nothing answers",
         "192.168.1.1",
         {},
         {"192.168.1.1", "8.8.8.8", "1.1.1.1"},
         State::FAILED,
         false,
         "No reply from the gateway or the internet"},
        {"no internet behind a good gateway",
         "192.168.1.1",
         {"192.168.1.1"},
         {"192.168.1.1", "8.8.8.8", "1.1.1.1"},
         State::FAILED,
         false,
         "Internet unreachable (gateway OK)"},
        {"everything answers",
         "192.168.1.1",
         {"192.168.1.1", "8.8.8.8"},
         {"192.168.1.1", "8.8.8.8"},
         State::COMPLETED,
         false,
         ""},
        {"no default gateway",
         "",
         {"8.8.8.8"},
         {},
         State::FAILED,
         false,
         "No default gateway found"},
        {"no ping: a gateway that refuses TCP, and refusals are no internet",
         "192.168.1.1",
         {},
         {"192.168.1.1", "8.8.8.8", "1.1.1.1"},
         State::FAILED,
         false,
         "Internet unreachable (gateway OK)",
         false,
         {"192.168.1.1", "8.8.8.8", "1.1.1.1"}},
        {"no ping: a silent gateway is proven by the internet",
         "192.168.1.1",
         {"8.8.8.8"},
         {"192.168.1.1", "8.8.8.8"},
         State::COMPLETED,
         false,
         "",
         false},
        {"no ping and silence everywhere",
         "192.168.1.1",
         {},
         {"192.168.1.1", "8.8.8.8", "1.1.1.1"},
         State::FAILED,
         false,
         "No reply from the internet",
         false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto r = run(row.gateway, row.answers, row.can_ping, row.refuses);
        CHECK(r.pinged == row.pinged);
        REQUIRE_FALSE(r.states.empty());
        CHECK(r.states.back() == row.end);
        CHECK(r.result.warning_message.empty() != row.warns);
        CHECK(r.result.error_message == row.error);
    }
    CHECK(run("192.168.1.1", {"8.8.8.8"}).states ==
          std::vector<State>{State::TESTING_GATEWAY, State::TESTING_INTERNET, State::COMPLETED});
}

TEST_CASE("network tester: a cancelled test stops without a final state",
          "[network][network_tester]") {
    std::vector<State> states;
    std::atomic<bool> cancelled{false};
    NetworkTester::Probes probes{[] { return std::string("192.168.1.1"); },
                                 [&cancelled](const std::string&, int) {
                                     cancelled = true;
                                     return Reply::ANSWERED;
                                 },
                                 {}};
    NetworkTester::run_sequence(
        probes, [&states](State s, const NetworkTester::TestResult&) { states.push_back(s); },
        cancelled);
    CHECK(states == std::vector<State>{State::TESTING_GATEWAY});
}

TEST_CASE_METHOD(LVGLTestFixture, "network test modal: each tester state maps to its three steps",
                 "[network][network_tester]") {
    using Overlay = NetworkSettingsOverlay;
    using Steps = std::array<StepState, 3>;
    NetworkTester::TestResult r;
    r.gateway_ip = "192.168.1.1";

    CHECK(Overlay::test_step_states(State::TESTING_GATEWAY, r) ==
          Steps{StepState::Completed, StepState::Active, StepState::Pending});

    r.gateway_ok = false;
    CHECK(Overlay::test_step_states(State::TESTING_INTERNET, r) ==
          Steps{StepState::Completed, StepState::Failed, StepState::Active});

    r.internet_ok = true;
    r.warning_message = "x";
    CHECK(Overlay::test_step_states(State::COMPLETED, r) ==
          Steps{StepState::Completed, StepState::Failed, StepState::Completed});
    CHECK_FALSE(Overlay::test_result_message(State::COMPLETED, r).empty());

    r.internet_ok = false;
    r.warning_message.clear();
    CHECK(Overlay::test_step_states(State::FAILED, r) ==
          Steps{StepState::Completed, StepState::Failed, StepState::Failed});
    CHECK(Overlay::test_result_message(State::FAILED, r) ==
          "No reply from the gateway or the internet");

    r.gateway_ok = true;
    CHECK(Overlay::test_step_states(State::FAILED, r) ==
          Steps{StepState::Completed, StepState::Completed, StepState::Failed});
    CHECK(Overlay::test_result_message(State::FAILED, r) == "Internet unreachable (gateway OK)");

    r.gateway_ok = false;
    r.gateway_unknown = true;
    CHECK(Overlay::test_step_states(State::FAILED, r) ==
          Steps{StepState::Completed, StepState::Pending, StepState::Failed});
    CHECK(Overlay::test_result_message(State::FAILED, r) == "No reply from the internet");

    r.gateway_ip.clear();
    CHECK(Overlay::test_step_states(State::FAILED, r) ==
          Steps{StepState::Failed, StepState::Pending, StepState::Pending});
    CHECK(Overlay::test_result_message(State::FAILED, r) == "No default gateway found");

    // And onto a real step widget: the gateway step is left pending, not spinning.
    lv_obj_t* parent = lv_obj_create(test_screen());
    ui_step_t steps[] = {{"Local", StepState::Pending},
                         {"Gateway", StepState::Pending},
                         {"Internet", StepState::Pending}};
    lv_obj_t* widget = ui_step_progress_create(parent, steps, 3, false);
    REQUIRE(widget != nullptr);
    Overlay::apply_test_steps(widget, Overlay::test_step_states(State::TESTING_GATEWAY, {}));
    CHECK(ui_step_progress_test_get_state(widget, 1) == StepState::Active);
    Overlay::apply_test_steps(widget, Overlay::test_step_states(State::FAILED, r));
    CHECK(ui_step_progress_test_get_state(widget, 0) == StepState::Failed);
    CHECK(ui_step_progress_test_get_state(widget, 1) == StepState::Pending);
    CHECK(ui_step_progress_test_get_state(widget, 2) == StepState::Pending);
}
