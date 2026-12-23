// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "service_mode.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ServiceMode;

namespace {

struct FakeRig {
    PrintState lifecycle = PrintState::Idle;
    bool ready = true;
    std::vector<std::string> calls;
    std::vector<bool> changes;

    ServiceMode mode{{
        [this] { return lifecycle; },
        [this] { return ready; },
        [this] { calls.emplace_back("hold"); },
        [this] { calls.emplace_back("release"); },
        [this] { calls.emplace_back("heaters_off"); },
        [this] { calls.emplace_back("motors_off"); },
        [this](bool a) { changes.push_back(a); },
    }};
};

} // namespace

TEST_CASE("service mode: entering holds the light, cools the heaters and releases the motors",
          "[service_mode]") {
    FakeRig rig;
    rig.mode.exit();
    CHECK(rig.calls.empty());
    CHECK(rig.changes.empty());

    CHECK(rig.mode.enter() == ServiceMode::EnterResult::Entered);
    CHECK(rig.mode.active());
    CHECK(rig.calls == std::vector<std::string>{"hold", "heaters_off", "motors_off"});
    CHECK(rig.changes == std::vector<bool>{true});

    CHECK(rig.mode.enter() == ServiceMode::EnterResult::AlreadyActive);
    CHECK(rig.calls.size() == 3);

    rig.mode.exit();
    CHECK_FALSE(rig.mode.active());
    CHECK(rig.calls.back() == "release");
    CHECK(rig.changes == std::vector<bool>{true, false});
}

TEST_CASE("service mode: refused during a job, allowed after one stopped", "[service_mode]") {
    struct Row {
        const char* name;
        PrintState state;
        ServiceMode::EnterResult result;
    };
    const Row rows[] = {
        {"printing", PrintState::Printing, ServiceMode::EnterResult::RefusedJobActive},
        {"paused", PrintState::Paused, ServiceMode::EnterResult::RefusedJobActive},
        {"preparing", PrintState::Preparing, ServiceMode::EnterResult::RefusedJobActive},
        {"cancelled", PrintState::Cancelled, ServiceMode::EnterResult::Entered},
        {"error", PrintState::Error, ServiceMode::EnterResult::Entered},
        {"complete", PrintState::Complete, ServiceMode::EnterResult::Entered},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        FakeRig rig;
        rig.lifecycle = row.state;
        CHECK(rig.mode.enter() == row.result);
        CHECK(rig.mode.active() == (row.result == ServiceMode::EnterResult::Entered));
        CHECK(rig.calls.empty() != rig.mode.active());
    }
}

TEST_CASE("service mode: refused until the printer is connected and ready", "[service_mode]") {
    FakeRig rig;
    rig.ready = false;
    CHECK(rig.mode.refusal() == ServiceMode::Refusal::NotReady);
    CHECK(rig.mode.enter() == ServiceMode::EnterResult::RefusedNotReady);
    CHECK_FALSE(rig.mode.active());
    CHECK(rig.calls.empty());

    rig.ready = true;
    CHECK(rig.mode.refusal() == ServiceMode::Refusal::None);
}

TEST_CASE("service mode: a print starting from elsewhere ends it", "[service_mode]") {
    FakeRig rig;
    REQUIRE(rig.mode.enter() == ServiceMode::EnterResult::Entered);
    rig.mode.on_lifecycle(PrintState::Idle);
    CHECK(rig.mode.active());
    rig.mode.on_lifecycle(PrintState::Preparing);
    CHECK_FALSE(rig.mode.active());
    CHECK(rig.calls.back() == "release");
}
