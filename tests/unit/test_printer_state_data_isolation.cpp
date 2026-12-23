// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "idle_timeout_busy.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"
#include "printer_versions_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

// A printer switch deinits PrinterState and rebuilds the UI on the same object,
// so what each domain kept about the last printer must be gone before the next
// one's first frame lands. A busy latch that survives reads as a blocking
// operation for the rest of the session; a paused flag, version, plugin facts
// and a kinematics that survive are the last printer's, shown as this one's.
TEST_CASE("a printer switch forgets what each domain kept about the last printer",
          "[core][printer_state][printer_switch]") {
    LVGLTestFixture fx;
    PrinterState& ps = get_printer_state();
    ps.init_subjects(false);

    // Seeded the way the last printer's frames leave them.
    ps.update_from_status(json{{"pause_resume", {{"is_paused", true}}}});
    ps.calibration_state().idle_timeout_busy().set_printing(
        true, helix::BusyClock::now() - 2 * helix::IdleTimeoutBusy::kSettle);
    ps.versions_state().set_klipper_version_internal("v0.12.0");
    ps.plugin_status_state().set_version("1.2.0");
    ps.plugin_status_state().set_disabled(true);
    helix::PrinterDiscovery hardware;
    hardware.set_kinematics("corexy");
    ps.set_hardware(std::move(hardware));
    helix::ui::UpdateQueue::instance().drain_until_empty();

    // Each seed took, or the checks below say nothing.
    REQUIRE(ps.is_blocking_operation_active());
    REQUIRE(ps.is_paused());
    REQUIRE(ps.versions_state().get_klipper_version_raw() == "v0.12.0");
    REQUIRE(ps.plugin_status_state().version() == "1.2.0");
    REQUIRE(ps.get_discovery().kinematics() == "corexy");

    ps.deinit_subjects();
    ps.init_subjects(false);

    CHECK_FALSE(ps.is_blocking_operation_active());
    CHECK_FALSE(ps.is_paused());
    CHECK(ps.versions_state().get_klipper_version_raw().empty());
    CHECK(ps.plugin_status_state().version().empty());
    CHECK_FALSE(ps.plugin_status_state().disabled());
    CHECK(ps.get_discovery().kinematics().empty());
}
