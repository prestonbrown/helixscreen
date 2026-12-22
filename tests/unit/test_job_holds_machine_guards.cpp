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
#include "../test_helpers/trait_probe_backend.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/update_checker.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/update_checker_test_access.h"
#include "upgrade_nudge.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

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

/// One RUNOUT-role toolhead sensor seeded with filament present, the
/// warning-toast hook captured, and the lifecycle drivable. Everything the
/// toast-suppression terms read except the AMS backend, whose type decides the
/// #1388 ownership arm - each subclass (or test body) installs the backend it
/// needs on top of this rig.
class SensorEdgeToastFixture : public LVGLTestFixture {
  public:
    PrinterState& printer_state = get_printer_state();
    FilamentSensorManager& mgr = FilamentSensorManager::instance();
    std::vector<std::string> warnings;

    SensorEdgeToastFixture() {
        PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);

        AmsState::instance().deinit_subjects();
        AmsState::instance().init_subjects(true);
        // Start from no backend so the only-signal case is the default and a
        // backend leaked by an earlier test cannot flip which arm suppresses.
        AmsState::instance().clear_backends();

        PostUnloadGraceTestAccess::reset(mgr);
        discover_filament_sensors(mgr, {"filament_switch_sensor toolhead_sensor"});
        mgr.set_role("filament_switch_sensor toolhead_sensor",
                     static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
        // Seed "filament present" so the empty reading below is a real edge.
        mgr.update_from_status(json{{"filament_switch_sensor toolhead_sensor",
                                     {{"filament_detected", true}, {"enabled", true}}}});
        PostUnloadGraceTestAccess::clear_startup_grace(mgr);

        helix::ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { warnings.push_back(msg); });
    }

    ~SensorEdgeToastFixture() override {
        helix::ui::set_test_notification_warning_hook(nullptr);
        PostUnloadGraceTestAccess::reset(mgr);
        AmsState::instance().set_backend(nullptr);
        AmsState::instance().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);
    }

    /// Install the backend whose type the ownership gate reads. Called from a
    /// subclass ctor or the top of a test body, before the sensor edge.
    void install_backend(std::unique_ptr<AmsBackend> backend) {
        AmsState::instance().set_backend(std::move(backend));
    }

    /// Report the toolhead sensor as empty and return how many "filament gone"
    /// toasts that produced. Filtered on the message rather than counting every
    /// warning so an unrelated toast from another subsystem cannot be mistaken
    /// for the one under test.
    ///
    /// On a backend that could be changing tools the toast serves a dwell before
    /// it fires, so the edge alone answers nothing; this drives past the dwell
    /// and asks whether the removal was reported AT ALL, which is what each gate
    /// below is about. A gate that suppresses the edge records no dwell either,
    /// so it still decides the count.
    size_t report_head_empty() {
        warnings.clear();
        mgr.update_from_status(json{{"filament_switch_sensor toolhead_sensor",
                                     {{"filament_detected", false}, {"enabled", true}}}});
        helix::ui::UpdateQueue::instance().drain();
        PostUnloadGraceTestAccess::age_removal_dwell(mgr, helix::kRunoutToastDwell +
                                                              std::chrono::seconds(1));
        mgr.update_from_status(json::object());
        helix::ui::UpdateQueue::instance().drain();
        size_t n = 0;
        for (const auto& w : warnings) {
            if (w.find("Filament removed") != std::string::npos) {
                ++n;
            }
        }
        return n;
    }
};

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

TEST_CASE_METHOD(SensorEdgeToastFixture,
                 "which head-empty edges toast, by backend and print lifecycle",
                 "[ams][ad5x][cfs][filament-sensor][job-holds-machine][1388]") {
    enum class Backend { None, Ad5x, Cfs, Plain, Parks, OwnsDuringJob, OwnsAlways };
    struct Row {
        const char* name;
        Backend backend;
        const char* state;
        PrintStartPhase phase; ///< a host-side pre-print block reads standby on the wire
        const char* then;      ///< later wire states, or nullptr
        const char* last;
        PrintState lifecycle;
        size_t toasts;
    };
    constexpr PrintStartPhase kNone = PrintStartPhase::IDLE;
    const Row row = GENERATE_COPY(values<Row>({
        {"AD5X, pre-print block", Backend::Ad5x, "standby", PrintStartPhase::BED_MESH, nullptr,
         nullptr, PrintState::Preparing, 1},
        {"AD5X idle unload", Backend::Ad5x, "standby", kNone, nullptr, nullptr, PrintState::Idle,
         0},
        {"AD5X mid-print", Backend::Ad5x, "printing", kNone, nullptr, nullptr, PrintState::Printing,
         1},
        {"idle, parks filament off the toolhead", Backend::Parks, "standby", kNone, nullptr,
         nullptr, PrintState::Idle, 0},
        {"idle, does not park", Backend::Plain, "standby", kNone, nullptr, nullptr,
         PrintState::Idle, 1},
        {"raises its own fault during the job", Backend::OwnsDuringJob, "printing", kNone, nullptr,
         nullptr, PrintState::Printing, 0},
        {"raises no fault", Backend::Plain, "printing", kNone, nullptr, nullptr,
         PrintState::Printing, 1},
        {"CFS mid-print", Backend::Cfs, "printing", kNone, nullptr, nullptr, PrintState::Printing,
         0},
        {"no backend mid-print", Backend::None, "printing", kNone, nullptr, nullptr,
         PrintState::Printing, 1},
        {"job-phase owner does not own it idle", Backend::OwnsAlways, "standby", kNone, nullptr,
         nullptr, PrintState::Idle, 1},
        // The CFS retracts into the box after print_stats reads complete.
        {"CFS retract after a completed print", Backend::Cfs, "printing", kNone, "complete",
         nullptr, PrintState::Complete, 0},
        {"CFS retract once back to idle", Backend::Cfs, "printing", kNone, "complete", "standby",
         PrintState::Idle, 0},
    }));
    INFO(row.name);

    BackendTraits traits;
    traits.parks_filament_off_toolhead_when_idle = row.backend == Backend::Parks;
    traits.raises_runout_fault_during_job =
        row.backend == Backend::OwnsDuringJob || row.backend == Backend::OwnsAlways;
    traits.raises_runout_fault = row.backend == Backend::OwnsAlways;
    if (row.backend == Backend::Ad5x) {
        install_backend(std::make_unique<AmsBackendAd5xIfs>(nullptr, nullptr));
    } else if (row.backend == Backend::Cfs) {
        install_backend(std::make_unique<helix::printer::AmsBackendCfs>(nullptr, nullptr));
    } else if (row.backend != Backend::None) {
        install_backend(std::make_unique<helix::test::TraitProbeBackend>(traits));
    }
    // A filament operation leaked by an earlier test suppresses the toast through another arm.
    REQUIRE_FALSE(AmsState::instance().is_filament_operation_active());

    drive_lifecycle(printer_state, row.state, row.phase);
    for (const char* state : {row.then, row.last}) {
        if (state)
            drive_lifecycle(printer_state, state);
    }
    REQUIRE(published_lifecycle(printer_state) == row.lifecycle);

    CHECK(report_head_empty() == row.toasts);
}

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
