// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// unload_filament() with an index no slot has is refused before any backend
// runs, on the backends whose own unload never reads the index (Happy Hare,
// ACE) or reads it only to fall back on the loaded lane (AFC, OpenAMS). Each
// valid index still sends exactly the command it did.

#include "../helix_test_fixture.h"
#include "../test_helpers/ace_backend_test_helper.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "../test_helpers/ams_backend_openams_fixtures.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_error.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "test_helpers/gcode_recording_api.h"
#include "test_helpers/registered_backend.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsBackendHappyHareTestHelper;
using helix::AmsResult;
using nlohmann::json;

TEST_CASE("Happy Hare unload refuses a gate it does not have and sends nothing",
          "[ams][happy_hare][unload_slot_guard]") {
    MoonrakerClientMock client;
    helix::PrinterState state;
    helix::test::GcodeRecordingApi api{client, state};
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(&api);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_filament_loaded(true);
    helper.set_current_slot(1);

    SECTION("gate 4 of four") {
        CHECK(helper.unload_filament(4).result == AmsResult::INVALID_SLOT);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(api.sent.empty());
    }
    SECTION("an index below every sentinel") {
        CHECK(helper.unload_filament(-4).result == AmsResult::INVALID_SLOT);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(api.sent.empty());
    }
    SECTION("the loaded gate still unloads") {
        REQUIRE(helper.unload_filament(1).success());
        helix::ui::UpdateQueue::instance().drain(); // a pre-op G28 hands off on the queue
        CHECK(api.contains("MMU_UNLOAD"));
    }
}

TEST_CASE("ACE unload refuses a slot it does not have and sends nothing",
          "[ams][ace][unload_slot_guard]") {
    AmsBackendAceTestHelper helper;
    helper.test_parse_info_response(json{{"slot_count", 4}});
    helper.set_running(true);

    SECTION("slot 4 of four") {
        CHECK(helper.unload_filament(4).result == AmsResult::INVALID_SLOT);
        CHECK(helper.captured_gcodes.empty());
        CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
    }
    SECTION("a valid slot still sends the unload") {
        REQUIRE(helper.unload_filament(1).success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_CHANGE_TOOL TOOL=-1"});
    }
    SECTION("the active-head sentinel still sends the unload") {
        REQUIRE(helper.unload_active_filament().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_CHANGE_TOOL TOOL=-1"});
    }
}

TEST_CASE_METHOD(helix::test::AfcFourRunningLanes,
                 "AFC unload refuses a lane it does not have instead of a bare TOOL_UNLOAD",
                 "[ams][afc][unload_slot_guard]") {
    helper.set_filament_loaded(true);

    SECTION("lane index 4 of four") {
        CHECK(helper.unload_filament(4).result == AmsResult::INVALID_SLOT);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a valid lane still names it") {
        REQUIRE(helper.unload_filament(1));
        CHECK(helper.captured_gcodes == std::vector<std::string>{"TOOL_UNLOAD LANE=lane2"});
    }
    SECTION("the bypass sentinel still sends a bare TOOL_UNLOAD") {
        helper.set_supports_bypass(true);
        helper.set_current_slot(-2);
        REQUIRE(helper.unload_filament(-2));
        CHECK(helper.captured_gcodes == std::vector<std::string>{"TOOL_UNLOAD"});
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "OpenAMS unload refuses a slot it does not have instead of the loaded lane",
                 "[ams][openams][unload_slot_guard]") {
    using namespace openams_json;
    helix::test::OpenAmsHarness backend;
    json m = manager(json::array({lane("loaded", "T1", 2), lane("loaded", "T2", 3)}));
    m["lanes"][1]["id"] = "fps1";
    backend.feed(m);

    SECTION("slot 4 of four") {
        CHECK(backend.unload_filament(4).result == AmsResult::INVALID_SLOT);
        CHECK(backend.operations.empty());
    }
    SECTION("a valid slot still unloads its lane") {
        REQUIRE(backend.unload_filament(3).success());
        CHECK(backend.operations == std::vector<std::string>{"OPENAMS_UNLOAD FPS=fps1"});
    }
}
