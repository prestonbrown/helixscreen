// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_cancel_offered.cpp
 * @brief A backend whose cancel() can never act offers no Cancel or Abort.
 *
 * The sidebar's Cancel and Device Operations' Abort both ask
 * can_cancel_operation(); a backend answering true there with a cancel() that
 * refuses whenever an operation runs shows the user a button that only fails.
 * Each backend is put into a running operation through its own status frames,
 * since with nothing in flight cancel() sends nothing and succeeds.
 */

#include "../helix_test_fixture.h"
#include "../test_helpers/qidi_box_test_access.h"
#include "ams_backend_multiace.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "core/update_queue.h"
#include "test_helpers/backend_harness.h"

#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// A head's feeder channel state, as the U1 and Multi-ACE firmware publish it.
json feed_frame(int head, const char* state) {
    const char* key = head <= 1 ? "filament_feed left" : "filament_feed right";
    return json{
        {key,
         {{"extruder" + std::to_string(head),
           {{"filament_detected", true}, {"channel_state", state}, {"channel_error", "ok"}}}}}};
}

json multiace_frame() {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    const std::string path = root + "tests/fixtures/multiace/head_mode_2ace_2feeder.json";
    std::ifstream f(path);
    INFO("fixture missing or unreadable: " << path);
    REQUIRE(f.is_open());
    json j;
    f >> j;
    return json{{"ace", j}};
}

struct CancelOfferedFixture : public HelixTestFixture {
    ~CancelOfferedFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE_METHOD(CancelOfferedFixture, "Backends whose cancel() cannot act offer no Cancel",
                 "[ams][cancel]") {
    SECTION("Snapmaker U1") {
        helix::test::StartedBackend<AmsBackendSnapmaker> backend;
        backend.fire_status(feed_frame(2, "load_feeding"));
        REQUIRE(backend.get_current_action() == AmsAction::LOADING);
        CHECK(backend.cancel().result == AmsResult::NOT_SUPPORTED);
        CHECK_FALSE(backend.can_cancel_operation());
    }
    SECTION("Multi-ACE, which cancels as the U1 does") {
        helix::test::StartedBackend<AmsBackendMultiAce> backend;
        backend.fire_status(multiace_frame());
        backend.fire_status(feed_frame(2, "unload_doing"));
        REQUIRE(backend.get_current_action() == AmsAction::UNLOADING);
        CHECK(backend.cancel().result == AmsResult::NOT_SUPPORTED);
        CHECK_FALSE(backend.can_cancel_operation());
    }
    SECTION("QIDI Box") {
        helix::test::StartedBackend<AmsBackendQidi> backend;
        fire_vars(backend, json{{"is_tool_change", 1}});
        REQUIRE(backend.get_current_action() == AmsAction::LOADING);
        CHECK(backend.cancel().result == AmsResult::NOT_SUPPORTED);
        CHECK_FALSE(backend.can_cancel_operation());
    }
}
