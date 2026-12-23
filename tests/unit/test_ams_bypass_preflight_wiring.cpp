// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_bypass_preflight_wiring.cpp
 * @brief AmsState::any_bypass_active() — the signal the pre-print check reads.
 *
 * PreflightValidator reasons purely over AmsState::collect_available_slots(), and
 * bypass is deliberately not a slot in that vector. So when the machine prints
 * from its bypass / external spool, no mapping can satisfy the gcode's T0 and the
 * validator would block every such print with "T0 has no filament loaded". The
 * validator's escape hatch is a bypass flag supplied by the caller, and this is
 * the accessor that supplies it.
 *
 * Pinned here separately from test_preflight_validator.cpp because the validator
 * tests are pure and never touch AmsState: a correct validator wired to a signal
 * that is always false would leave the bug fully intact and every one of those
 * tests green.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_bypass.h"
#include "ams_backend_mock.h"
#include "ams_state.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Install a started mock backend and hand back the raw pointer.
AmsBackendMock* install_mock(AmsState& ams, int slots) {
    auto mock = std::make_unique<AmsBackendMock>(slots);
    auto* raw = mock.get();
    ams.set_backend(std::move(mock));
    raw->start();
    REQUIRE(helix::test::unload_for_bypass(*raw));
    return raw;
}

/// Clear AmsState's backends on scope exit. AmsState is a singleton, so a test
/// that installs a backend and walks away leaves it live for every test that
/// runs afterwards.
struct ScopedBackends {
    ~ScopedBackends() {
        AmsState::instance().set_backend(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AmsState bypass check covers every backend, not just the first",
                 "[ams][ams_state][bypass]") {
    ScopedBackends cleanup;
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    // set_backend() clears and installs backend 0; add_backend() appends backend 1.
    auto* primary = install_mock(ams, 4);
    auto secondary_owned = std::make_unique<AmsBackendMock>(4);
    auto* secondary = secondary_owned.get();
    REQUIRE(ams.add_backend(std::move(secondary_owned)) == 1);
    secondary->start();
    REQUIRE(helix::test::unload_for_bypass(*secondary));

    REQUIRE_FALSE(ams.any_bypass_active());

    // Bypass on the SECOND backend only. A get_backend()-based implementation
    // (backend 0 alone) reports false here and the false block returns.
    REQUIRE(secondary->enable_bypass().success());
    REQUIRE_FALSE(primary->is_bypass_active());
    REQUIRE(secondary->is_bypass_active());
    CHECK(ams.any_bypass_active());
}
