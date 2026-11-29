// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// AmsBackendAd5xIfs::enable_bypass() refuses while the head sensor its unload
// routing trusts holds filament, as every other bypass backend does.

#include "../helix_test_fixture.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_error.h"
#include "test_helpers/backend_harness.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackendAd5xIfs;
using helix::AmsResult;
using json = nlohmann::json;

namespace {

json head_switch(bool detected) {
    return json{{"zmod_ifs_switch_sensor head_switch_sensor", {{"filament_detected", detected}}}};
}

bool sent_gcode(helix::test::WiredBackend<AmsBackendAd5xIfs>& backend) {
    const auto& calls = backend.wire().fake_client().rpc_calls;
    return std::any_of(calls.begin(), calls.end(),
                       [](const auto& c) { return c.method == "printer.gcode.script"; });
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "AD5X IFS refuses bypass while the head holds filament",
                 "[ams][ad5x_ifs][bypass][bypass_guard]") {
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    backend.wire().fake_client().rpc_calls.clear();

    SECTION("filament at the head switch") {
        backend.fire_status(head_switch(true));
        // The reading the bypass chain asks before it enables.
        REQUIRE(backend.load_unloads_toolhead_now());
        const auto err = backend.enable_bypass();
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.technical_msg == "Unload filament first");
        CHECK_FALSE(backend.is_bypass_active());
        CHECK_FALSE(sent_gcode(backend));
    }
    SECTION("an empty head still enables bypass") {
        backend.fire_status(head_switch(false));
        REQUIRE_FALSE(backend.load_unloads_toolhead_now());
        REQUIRE(backend.enable_bypass().success());
        CHECK(backend.is_bypass_active());
    }
}
