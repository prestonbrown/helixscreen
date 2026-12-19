// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_idle_cancel_sends_nothing.cpp
 * @brief A cancel with no operation in flight sends nothing, on every backend.
 *
 * Each backend's cancel command is a machine command: CANCEL_PRINT on a CFS,
 * an unload on an ACE, a driver unlock on an AD5X IFS. A cancel that arrives
 * with nothing in flight (an Abort tapped as the operation ends, a caller
 * that does not check) must reach none of them. With an operation in flight
 * each backend sends what it always has.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ace_backend_test_helper.h"
#include "../test_helpers/ace_test_access.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "../test_helpers/cfs_test_fixtures.h"
#include "ams_backend.h"
#include "ams_backend_toolchanger.h"
#include "ams_error.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "system/telemetry_manager.h"
#include "test_helpers/backend_harness.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace ace_fixtures;
using helix::test::CfsRemapHelper;
using helix::test::TestableAd5xIfsBackend;

// CFS: CANCEL_PRINT

TEST_CASE("An idle CFS cancel sends nothing", "[ams][cfs][cancel][idle_cancel]") {
    auto& tm = TelemetryManager::instance();
    helix::test::StartedBackend<CfsRemapHelper> backend;
    REQUIRE(backend.get_current_action() == AmsAction::IDLE);
    const auto cancels_before = tm.print_cancels_requested();

    CHECK(backend.cancel().success());
    CHECK(backend.captured.empty());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(tm.print_cancels_requested() == cancels_before);
}

TEST_CASE("A CFS cancel with an operation in flight sends what it always has",
          "[ams][cfs][cancel][idle_cancel]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;

    SECTION("a fault left standing: CANCEL_PRINT") {
        CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
        CfsTestAccess::set_filament_sensor(backend, true, false);
        CfsTestAccess::complete_action(backend);
        REQUIRE(backend.get_current_action() == AmsAction::ERROR);
        backend.captured.clear();

        REQUIRE(backend.cancel().success());
        CHECK(backend.captured == std::vector<std::string>{"CANCEL_PRINT"});
    }
    SECTION("an operation the CFS reports running: refused as busy, nothing sent") {
        CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
        backend.captured.clear();

        CHECK(backend.cancel().result == AmsResult::BUSY);
        CHECK(backend.captured.empty());
    }
}

// ACE: ACE_CHANGE_TOOL TOOL=-1, an unload

TEST_CASE("An idle ACE cancel sends nothing", "[ams][ace][cancel][idle_cancel]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    AceTestAccess::parse_ace(helper, make_acepro_manager_object(2));
    const auto before = helper.get_test_system_info();
    REQUIRE(before.action == AmsAction::IDLE);

    CHECK(helper.cancel().success());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helper.captured_gcodes.empty());
    const auto after = helper.get_test_system_info();
    CHECK(after.action == AmsAction::IDLE);
    CHECK(after.current_slot == before.current_slot);
    CHECK(after.filament_loaded == before.filament_loaded);
}

TEST_CASE("An ACE cancel during a load sends the unload it always has",
          "[ams][ace][cancel][idle_cancel]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    AceTestAccess::parse_ace(helper, make_acepro_manager_object(-1));
    REQUIRE(helper.load_filament(2).success());
    REQUIRE(helper.get_test_system_info().action == AmsAction::LOADING);
    helper.captured_gcodes.clear();

    REQUIRE(helper.cancel().success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_CHANGE_TOOL TOOL=-1"});
    CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
}

// AD5X IFS: IFS_UNLOCK

TEST_CASE("An idle AD5X IFS cancel sends nothing", "[ams][ad5x_ifs][cancel][idle_cancel]") {
    helix::test::StartedBackend<TestableAd5xIfsBackend> backend;
    REQUIRE(backend.get_current_action() == AmsAction::IDLE);
    backend.captured_gcodes.clear();

    CHECK(backend.cancel().success());
    CHECK(backend.captured_gcodes.empty());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
}

TEST_CASE("An AD5X IFS cancel with an operation in flight sends what it always has",
          "[ams][ad5x_ifs][cancel][idle_cancel]") {
    helix::test::StartedBackend<TestableAd5xIfsBackend> backend;

    SECTION("a timed-out operation's fault: IFS_UNLOCK") {
        helix::Ad5xIfsTestAccess::set_action(backend, AmsAction::LOADING);
        helix::Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(120));
        REQUIRE(backend.get_current_action() == AmsAction::ERROR);
        backend.captured_gcodes.clear();

        REQUIRE(backend.cancel().success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_UNLOCK"});
        CHECK(backend.get_current_action() == AmsAction::IDLE);
    }
    SECTION("an operation the IFS reports running: Cancel sends IFS_UNLOCK and clears the action") {
        helix::Ad5xIfsTestAccess::set_action(backend, AmsAction::LOADING);
        backend.captured_gcodes.clear();

        REQUIRE(backend.cancel().success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_UNLOCK"});
        CHECK(backend.get_current_action() == AmsAction::IDLE);
    }
}

// Every backend the factory builds

namespace {

/// AmsType is a plain 0..N enum with no sentinel; create() returns nullptr for
/// what it does not know, so probing past the last value picks up an added type.
constexpr int kAmsTypeProbeLimit = 64;

struct IdleCancelFixture : public LVGLTestFixture {
    IdleCancelFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
};

} // namespace

TEST_CASE_METHOD(IdleCancelFixture,
                 "Every backend the factory builds sends nothing on an idle cancel",
                 "[ams][cancel][idle_cancel][factory]") {
    int checked = 0;
    for (int raw = 1; raw < kAmsTypeProbeLimit; ++raw) {
        const auto type = static_cast<helix::AmsType>(raw);
        auto backend = helix::AmsBackend::create(type, api.get(), &mock_client);
        if (!backend) {
            continue;
        }
        CAPTURE(helix::ams_type_to_string(type));
        REQUIRE(backend->get_type() == type);
        // Tool Changer refuses to start until tools are discovered.
        if (auto* tc = dynamic_cast<helix::AmsBackendToolChanger*>(backend.get())) {
            tc->set_discovered_tools({"tool0", "tool1"});
        }
        REQUIRE(backend->start().success());
        REQUIRE(backend->is_running());
        REQUIRE(backend->get_current_action() == helix::AmsAction::IDLE);
        helix::ui::UpdateQueue::instance().drain();
        mock_client.clear_gcode_script_history();

        const helix::AmsError err = backend->cancel();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(err.success());
        CHECK(mock_client.gcode_script_history().empty());
        CHECK(backend->get_current_action() == helix::AmsAction::IDLE);
        backend->stop();
        ++checked;
    }
    CHECK(checked >= 3);
}
