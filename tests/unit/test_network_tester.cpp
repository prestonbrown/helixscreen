// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_network_tester.cpp
 * @brief The connectivity test's sequencing, and how the network test modal's steps show it.
 */

#include "ui_overlay_network_settings.h"

#include "../lvgl_test_fixture.h"
#include "network_tester.h"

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

/// Runs the sequence with the given gateway and a ping that answers only `answers`.
Run run(const std::string& gateway, std::vector<std::string> answers) {
    Run r;
    NetworkTester::Probes probes{[gateway] { return gateway; },
                                 [&r, answers](const std::string& host, int) {
                                     r.pinged.push_back(host);
                                     for (const auto& a : answers)
                                         if (a == host)
                                             return true;
                                     return false;
                                 }};
    std::atomic<bool> cancelled{false};
    r.result = NetworkTester::run_sequence(
        probes, [&r](State s, const NetworkTester::TestResult&) { r.states.push_back(s); },
        cancelled);
    return r;
}

} // namespace

TEST_CASE("network tester: a gateway that drops ping does not stop the internet check",
          "[network][network_tester]") {
    auto r = run("192.168.1.1", {"8.8.8.8"});
    REQUIRE(r.pinged == std::vector<std::string>{"192.168.1.1", "8.8.8.8"});
    CHECK_FALSE(r.result.gateway_ok);
    CHECK(r.result.internet_ok);
    CHECK(r.result.error_message.empty());
    CHECK_FALSE(r.result.warning_message.empty());
    CHECK(r.states ==
          std::vector<State>{State::TESTING_GATEWAY, State::TESTING_INTERNET, State::COMPLETED});
}

TEST_CASE("network tester: nothing answering fails, naming both", "[network][network_tester]") {
    auto r = run("192.168.1.1", {});
    CHECK(r.pinged == std::vector<std::string>{"192.168.1.1", "8.8.8.8", "1.1.1.1"});
    CHECK(r.states.back() == State::FAILED);
    CHECK(r.result.error_message == "No reply from the gateway or the internet");
}

TEST_CASE("network tester: a good gateway with no internet fails on the internet",
          "[network][network_tester]") {
    auto r = run("192.168.1.1", {"192.168.1.1"});
    CHECK(r.states.back() == State::FAILED);
    CHECK(r.result.gateway_ok);
    CHECK(r.result.error_message == "Internet unreachable (gateway OK)");
}

TEST_CASE("network tester: every step answering passes clean", "[network][network_tester]") {
    auto r = run("192.168.1.1", {"192.168.1.1", "8.8.8.8"});
    CHECK(r.states.back() == State::COMPLETED);
    CHECK(r.result.warning_message.empty());
}

TEST_CASE("network tester: no default gateway fails before any ping", "[network][network_tester]") {
    auto r = run("", {"8.8.8.8"});
    CHECK(r.pinged.empty());
    CHECK(r.states.back() == State::FAILED);
    CHECK(r.result.error_message == "No default gateway found");
}

TEST_CASE("network tester: a cancelled test stops without a final state",
          "[network][network_tester]") {
    std::vector<State> states;
    std::atomic<bool> cancelled{false};
    NetworkTester::Probes probes{[] { return std::string("192.168.1.1"); },
                                 [&cancelled](const std::string&, int) {
                                     cancelled = true;
                                     return true;
                                 }};
    NetworkTester::run_sequence(
        probes, [&states](State s, const NetworkTester::TestResult&) { states.push_back(s); },
        cancelled);
    CHECK(states == std::vector<State>{State::TESTING_GATEWAY});
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "network test modal: no default gateway leaves the gateway step pending, not spinning",
    "[network][network_tester]") {
    using Overlay = NetworkSettingsOverlay;
    lv_obj_t* parent = lv_obj_create(test_screen());
    ui_step_t steps[] = {{"Local", StepState::Pending},
                         {"Gateway", StepState::Pending},
                         {"Internet", StepState::Pending}};
    lv_obj_t* widget = ui_step_progress_create(parent, steps, 3, false);
    REQUIRE(widget != nullptr);

    NetworkTester::TestResult r;
    Overlay::apply_test_steps(widget, Overlay::test_step_states(State::TESTING_GATEWAY, r));
    CHECK(ui_step_progress_test_get_state(widget, 1) == StepState::Active);

    r.error_message = "No default gateway found";
    Overlay::apply_test_steps(widget, Overlay::test_step_states(State::FAILED, r));
    CHECK(ui_step_progress_test_get_state(widget, 0) == StepState::Failed);
    CHECK(ui_step_progress_test_get_state(widget, 1) == StepState::Pending);
    CHECK(ui_step_progress_test_get_state(widget, 2) == StepState::Pending);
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

    r.gateway_ip.clear();
    CHECK(Overlay::test_step_states(State::FAILED, r) ==
          Steps{StepState::Failed, StepState::Pending, StepState::Pending});
    CHECK(Overlay::test_result_message(State::FAILED, r) == "No default gateway found");
}
