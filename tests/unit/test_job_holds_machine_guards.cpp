// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_job_holds_machine_guards.cpp
 * @brief Print-state guards that must count Preparing, not just PRINTING/PAUSED.
 *
 * Run with: ./build/bin/helix-tests "[job-holds-machine]"
 *
 * Two consumers of the published `print_lifecycle` subject that used to compare
 * the raw job state against PRINTING (|| PAUSED) and now ask
 * job_holds_machine():
 *
 *  1. FilamentSensorManager's AD5X-IFS idle-unload toast suppression. The
 *     firmware pulls filament back out of the toolhead between prints, so a
 *     head-sensor-empty while nothing is running is noise. A head-empty during
 *     a host-side pre-print block is NOT that, and swallowing it hides a real
 *     failure at the worst possible moment.
 *
 *  2. UpgradeNudge's visibility gate. A user who has just committed to a print
 *     is the last person who wants an upgrade prompt, and a paused print is
 *     still mid-print.
 *
 *  3. The sensor-edge toast's runout-surface ownership term (#1388): during a
 *     job, a backend that raises its own runout fault owns the surface and the
 *     toast yields; a backend with no fault of its own (or no backend at all)
 *     keeps the toast, because there it is the only runout signal.
 *
 * Both are driven through the real subject, never by writing
 * print_state_enum directly: the lifecycle is published by
 * PrinterPrintState::publish_lifecycle_state(), which only runs from
 * update_from_status() and set_print_start_state(). Poking the raw job-state
 * subject leaves print_lifecycle stale, and every assertion here would then
 * pass for the wrong reason.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/post_unload_grace_test_access.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/update_checker.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/update_checker_test_access.h"
#include "upgrade_nudge.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

// Friend shim reaching FilamentSensorManager's private state. Per-TU class (same
// idiom as BypassArmingTestAccess / RunoutScopeTestAccess) to avoid an ODR clash
// with the other suites' shims.

namespace {

/// Drive the published print_lifecycle subject the way production does.
///
/// @param wire_state print_stats.state as Moonraker spells it
/// @param phase      live pre-print phase; IDLE means none is running
///
/// A host-side pre-print block is (standby, phase != IDLE): the printer has not
/// been handed the job yet, so the wire still reads standby while the lifecycle
/// is already Preparing. That combination is exactly what the old
/// `PRINTING || PAUSED` comparison could not express.
void drive_lifecycle(PrinterState& ps, const char* wire_state,
                     PrintStartPhase phase = PrintStartPhase::IDLE) {
    ps.update_from_status(json{{"print_stats", {{"state", wire_state}}}});
    ps.print_state().set_print_start_state(phase, "", 0);
    // set_print_start_state defers, and its callback publishes the lifecycle.
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

PrintState published_lifecycle(PrinterState& ps) {
    return ps.print_state().get_print_lifecycle();
}

/// UpgradeNudge asks UpdateChecker whether anything is worth nudging about
/// before it ever looks at print state, so the gate is unreachable until a
/// release is cached.
class UpgradeNudgeFixture : public LVGLTestFixture {
  public:
    PrinterState& printer_state = get_printer_state();

    UpgradeNudgeFixture() {
        PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);
        UpdateCheckerTestAccess::seed_available_update(UpdateChecker::instance());
        // Normal is the intensity at which the badge query is the visibility
        // gate alone: no dismissal check on top of it.
        Config::get_instance()->set<std::string>("/upgrade_nudge/intensity", "normal");
        UpgradeNudge::instance().reload();
    }

    ~UpgradeNudgeFixture() override {
        UpdateChecker::instance().clear_cache();
        Config::get_instance()->set<std::string>("/upgrade_nudge/intensity", "off");
        UpgradeNudge::instance().reload();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);
    }

    /// The query the Settings icon's red dot goes by.
    bool visible() const {
        return UpgradeNudge::instance().should_show_settings_badge();
    }
};

} // namespace

TEST_CASE_METHOD(UpgradeNudgeFixture, "upgrade nudge hides while a job owns the machine",
                 "[updates][upgrade-nudge][job-holds-machine]") {
    REQUIRE(UpdateChecker::instance().has_update_available());
    REQUIRE(UpgradeNudge::instance().get_intensity() == UpgradeNudge::Intensity::Normal);

    drive_lifecycle(printer_state, "standby");
    CHECK(visible());
    drive_lifecycle(printer_state, "printing");
    CHECK_FALSE(visible());
    drive_lifecycle(printer_state, "paused");
    CHECK_FALSE(visible());
    drive_lifecycle(printer_state, "complete");
    REQUIRE(published_lifecycle(printer_state) == PrintState::Complete);
    CHECK(visible());
    drive_lifecycle(printer_state, "standby", PrintStartPhase::HOMING);
    REQUIRE(published_lifecycle(printer_state) == PrintState::Preparing);
    CHECK_FALSE(visible());
}
