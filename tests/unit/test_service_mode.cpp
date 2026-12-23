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

TEST_CASE("service mode: a print starting from elsewhere ends it", "[service_mode]") {
    FakeRig rig;
    REQUIRE(rig.mode.enter() == ServiceMode::EnterResult::Entered);
    rig.mode.on_lifecycle(PrintState::Idle);
    CHECK(rig.mode.active());
    rig.mode.on_lifecycle(PrintState::Preparing);
    CHECK_FALSE(rig.mode.active());
    CHECK(rig.calls.back() == "release");
}
