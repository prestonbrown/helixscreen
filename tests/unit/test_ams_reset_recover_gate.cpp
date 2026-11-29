// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// ACE reset() runs the shared precondition check (started, not busy) that Happy
// Hare's and AFC's do; recover() needs only a started backend, because a stuck
// operation is what it is for.

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/ace_backend_test_helper.h"
#include "ams_error.h"
#include "ams_types.h"
#include "config.h"
#include "printer_discovery.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsResult;

TEST_CASE_METHOD(HelixTestFixture, "ACE reset refuses before start and while busy",
                 "[ams][ace][reset_recover_gate]") {
    AmsBackendAceTestHelper helper;

    SECTION("not started") {
        CHECK(helper.reset().result == AmsResult::NOT_CONNECTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("busy loading") {
        helper.set_running(true);
        helper.set_test_action(AmsAction::LOADING);
        CHECK(helper.reset().result == AmsResult::BUSY);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("idle and started still sends ACE_RESET") {
        helper.set_running(true);
        REQUIRE(helper.reset().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_RESET"});
    }
}

TEST_CASE_METHOD(HelixTestFixture, "ACE recover needs a started backend and works while busy",
                 "[ams][ace][reset_recover_gate]") {
    AmsBackendAceTestHelper helper;

    SECTION("not started") {
        CHECK(helper.recover().result == AmsResult::NOT_CONNECTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("busy loading still sends ACE_RECOVER") {
        helper.set_running(true);
        helper.set_test_action(AmsAction::LOADING);
        REQUIRE(helper.recover().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_RECOVER"});
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE reset and recover are unavailable on native GoKlipper",
                 "[ams][ace][reset_recover_gate][reset_availability]") {
    helix::Config::get_instance();
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helix::PrinterDiscovery hw;

    SECTION("filament_hub: neither command exists, nothing is sent") {
        hw.parse_objects(nlohmann::json::array({"configfile", "filament_hub"}));
        helper.set_discovery(hw);
        CHECK_FALSE(helper.reset_available());
        CHECK_FALSE(helper.recover_available());
        CHECK(helper.reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.recover().result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a community ace object keeps both") {
        hw.parse_objects(nlohmann::json::array({"configfile", "ace"}));
        helper.set_discovery(hw);
        CHECK(helper.reset_available());
        CHECK(helper.recover_available());
        REQUIRE(helper.reset().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_RESET"});
    }
}
