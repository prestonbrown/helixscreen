// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AD5X IFS bypass with filament at the toolhead would feed the external spool
// into a head that still holds a lane's strand, so enable_bypass() refuses it
// with the "Unload filament first" error Happy Hare and ACE give.

#include "../helix_test_fixture.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_error.h"
#include "test_helpers/ad5x_ifs_test_access.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsBackendAd5xIfs;
using helix::AmsResult;

namespace {

class CapturingAd5x : public AmsBackendAd5xIfs {
  public:
    CapturingAd5x() : AmsBackendAd5xIfs(nullptr, nullptr) {}

    std::vector<std::string> captured_gcodes;

    helix::AmsError execute_gcode(const std::string& gcode) override {
        captured_gcodes.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()>) override {
        captured_gcodes.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>,
                                  helix::SharedCallback<void(const MoonrakerError&)>,
                                  bool) override {
        captured_gcodes.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "AD5X IFS refuses bypass while the head holds filament",
                 "[ams][ad5x_ifs][bypass][bypass_guard]") {
    CapturingAd5x backend;
    Ad5xIfsTestAccess::set_running(backend, true);

    SECTION("filament at the head switch") {
        Ad5xIfsTestAccess::set_head_switch(backend, /*seen=*/true, /*present=*/true);
        const auto err = backend.enable_bypass();
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.technical_msg == "Unload filament first");
        CHECK_FALSE(backend.is_bypass_active());
        CHECK(backend.captured_gcodes.empty());
    }
    SECTION("an empty head still enables bypass") {
        Ad5xIfsTestAccess::set_head_switch(backend, /*seen=*/true, /*present=*/false);
        REQUIRE(backend.enable_bypass().success());
        CHECK(backend.is_bypass_active());
    }
}
