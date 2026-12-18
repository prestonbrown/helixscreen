// tests/test_helpers/afc_wire.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// An AFC rig as the --test printer serves it (MoonrakerClientMock under an AFC
// HELIX_MOCK_AMS mode), for tests of what the UI does with one: its status in the
// firmware's own shape, its discovery, and the production backend they drive.
#pragma once

#include "ams_backend_afc.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "runtime_config.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/moonraker_client_mock_test_access.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/scoped_runtime_config.h"

#include <map>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace helix::test {

/// An AFC rig the --test printer runs: every AFC object it publishes, and the
/// discovery its object list yields.
struct AfcRig {
    nlohmann::json status;
    helix::PrinterDiscovery discovery;
};

/// The rig the --test printer runs under HELIX_MOCK_AMS=@p mode: "afc" (one Box
/// Turtle of @p lanes lanes) or a multi-unit layout such as "multi", "mixed" or
/// "torture" (src/mock/moonraker_client_mock_afc.cpp), whose lanes are fixed.
inline AfcRig afc_rig(const char* mode, int lanes = 4) {
    ScopedRuntimeConfig scoped;
    get_runtime_config()->mock_ams_gate_count = lanes;
    ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    ScopedEnv fill{"HELIX_MOCK_AMS_FILL", nullptr};
    const MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    return {MoonrakerClientMockTestAccess::afc_rig_status(mock), mock.hardware()};
}

/// afc_rig(@p mode) built once per process, for the fixtures that bring one up in every
/// case. Only for a rig no case alters: the status is the rig at rest.
inline const AfcRig& shared_afc_rig(const char* mode) {
    static std::map<std::string, AfcRig> rigs;
    auto it = rigs.find(mode);
    if (it == rigs.end()) {
        it = rigs.emplace(mode, afc_rig(mode)).first;
    }
    return it->second;
}

/// The Box Turtle the --test printer runs with @p lanes lanes: lane 1 in the
/// toolhead, lanes 1-3 linked to the mock Spoolman's spools 1-3, lane 4
/// unlinked and weightless.
inline AfcRig afc_boxturtle(int lanes = 4) {
    return afc_rig("afc", lanes);
}

/// Brings @p afc up the way a printer does: discovery, start, then the rig's
/// full status.
template <typename Backend> void bring_up_afc(Backend& afc, const AfcRig& unit) {
    afc.set_discovery(unit.discovery);
    REQUIRE(afc.start().success());
    helix::ui::UpdateQueue::instance().drain_until_empty();
    afc.fire_status(unit.status);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

/// A production AFC backend over its own harness, brought up on @p unit and
/// owned by the test, for a case nothing registers.
template <typename Backend = AmsBackendAfc> class StartedAfc : public WiredBackend<Backend> {
  public:
    explicit StartedAfc(const AfcRig& unit = afc_boxturtle()) {
        bring_up_afc(*this, unit);
    }
};

/// A production AFC backend that AmsState owns, stamped, then brought up on
/// @p unit. AmsState's subjects are the caller's to initialize.
template <typename Backend = AmsBackendAfc>
class RegisteredAfc : public RegisteredBackend<WiredBackend<Backend>> {
  public:
    explicit RegisteredAfc(const AfcRig& unit = afc_boxturtle()) {
        bring_up_afc(**this, unit);
    }
};

} // namespace helix::test
