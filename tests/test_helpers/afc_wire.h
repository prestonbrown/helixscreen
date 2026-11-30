// tests/test_helpers/afc_wire.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// One Box Turtle under AFC as the --test printer serves it (MoonrakerClientMock
// under HELIX_MOCK_AMS=afc), for tests of what the UI does with one: its status
// in the firmware's own shape, its discovery, and the production backend they
// drive.
#pragma once

#include "ams_backend_afc.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "runtime_config.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/scoped_runtime_config.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace helix::test {

/// The --test printer's Box Turtle: every AFC object it publishes, and the
/// discovery its object list yields.
struct AfcBoxTurtle {
    nlohmann::json status;
    helix::PrinterDiscovery discovery;
};

/// The Box Turtle the --test printer runs with @p lanes lanes: lane 1 in the
/// toolhead, lanes 1-3 linked to the mock Spoolman's spools 1-3, lane 4
/// unlinked and weightless.
inline AfcBoxTurtle afc_boxturtle(int lanes = 4) {
    ScopedRuntimeConfig scoped;
    get_runtime_config()->mock_ams_gate_count = lanes;
    ScopedEnv ams{"HELIX_MOCK_AMS", "afc"};
    ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    ScopedEnv fill{"HELIX_MOCK_AMS_FILL", nullptr};
    const MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    return {mock.impl().afc_boxturtle_status_json(), mock.hardware()};
}

/// Brings @p afc up the way a printer does: discovery, start, then the unit's
/// full status.
template <typename Backend> void bring_up_afc(Backend& afc, const AfcBoxTurtle& unit) {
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
    explicit StartedAfc(const AfcBoxTurtle& unit = afc_boxturtle()) {
        bring_up_afc(*this, unit);
    }
};

/// A production AFC backend that AmsState owns, stamped, then brought up on
/// @p unit. AmsState's subjects are the caller's to initialize.
template <typename Backend = AmsBackendAfc>
class RegisteredAfc : public RegisteredBackend<WiredBackend<Backend>> {
  public:
    explicit RegisteredAfc(const AfcBoxTurtle& unit = afc_boxturtle()) {
        bring_up_afc(**this, unit);
    }
};

} // namespace helix::test
