// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_ams_post_unload_runout_grace.cpp
 * @brief The one-shot, time-bounded runout grace an unload leaves behind: the toolhead sensor can
 * clear after the action has settled.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/post_unload_grace_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/print_status_widget_test_access.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "src/ui/panel_widgets/print_status_model.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::printer;

namespace {

/// A mock backend whose reported action and toolhead-loaded flag are directly
/// settable, so an operation can be walked through its sub-phases exactly as
/// the firmware reports them. Everything else is AmsBackendMock's behavior.
class GraceProbeBackend : public AmsBackendMock {
  public:
    GraceProbeBackend() : AmsBackendMock(4) {}

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.action = reported_action_;
        info.filament_loaded = reported_loaded_;
        return info;
    }

    void report_action(AmsAction a) {
        reported_action_ = a;
    }
    void report_loaded(bool v) {
        reported_loaded_ = v;
    }

  private:
    AmsAction reported_action_ = AmsAction::IDLE;
    bool reported_loaded_ = false;
};

/// Install a probe backend and settle AmsState on a known IDLE baseline, so the
/// first transition a test drives is the one it means to drive.
GraceProbeBackend* install_probe() {
    auto backend = std::make_unique<GraceProbeBackend>();
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    raw->report_action(AmsAction::IDLE);
    AmsState::instance().sync_from_backend();
    return raw;
}

/// Walk the backend through one reported action and let AmsState observe it.
void step(GraceProbeBackend* backend, AmsAction action) {
    backend->report_action(action);
    AmsState::instance().sync_from_backend();
}

bool armed() {
    return AmsStateTestAccess::post_unload_runout_grace_armed(AmsState::instance());
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "An unload arms a grace that one take spends and time ends",
                 "[runout][grace][ams]") {
    auto& ams = AmsState::instance();
    // PrinterState first: AmsState observes its print_state_enum subject.
    get_printer_state().init_subjects(false);
    ams.init_subjects(false);
    auto* backend = install_probe();

    // The action is overwritten by sub-phases, so an unload can end CUTTING to IDLE (K2 Plus).
    step(backend, AmsAction::UNLOADING);
    step(backend, AmsAction::CUTTING);
    CHECK_FALSE(armed()); // not until the operation ends
    step(backend, AmsAction::IDLE);

    // The toast path peeks; only the idle runout modal takes the shot.
    CHECK(ams.post_unload_runout_grace_armed());
    CHECK(ams.post_unload_runout_grace_armed());
    AmsStateTestAccess::age_post_unload_runout_grace(ams, AmsStateTestAccess::grace_window() -
                                                              std::chrono::seconds(1));
    CHECK(ams.consume_post_unload_runout_grace());
    CHECK_FALSE(ams.post_unload_runout_grace_armed());
    CHECK_FALSE(ams.consume_post_unload_runout_grace());

    // An operation with no unload does not re-arm it, and a fresh unload does.
    step(backend, AmsAction::LOADING);
    step(backend, AmsAction::IDLE);
    CHECK_FALSE(armed());
    step(backend, AmsAction::UNLOADING);
    step(backend, AmsAction::IDLE);
    CHECK(armed());
    // Filament back at the toolhead retires it.
    backend->report_loaded(true);
    ams.sync_from_backend();
    CHECK_FALSE(armed());

    ams.clear_backends();
}

TEST_CASE_METHOD(LVGLTestFixture, "Nothing is left armed without a fresh unload on this backend",
                 "[runout][grace][ams]") {
    enum class Cause { NoUnload, FilamentBack, Expired, BackendGone, GoneMidUnload };
    const Cause cause = GENERATE(Cause::NoUnload, Cause::FilamentBack, Cause::Expired,
                                 Cause::BackendGone, Cause::GoneMidUnload);
    CAPTURE(static_cast<int>(cause));
    auto& ams = AmsState::instance();
    get_printer_state().init_subjects(false);
    ams.init_subjects(false);
    auto* backend = install_probe();

    if (cause == Cause::NoUnload) {
        step(backend, AmsAction::HEATING);
        step(backend, AmsAction::LOADING);
        step(backend, AmsAction::IDLE);
    } else if (cause == Cause::GoneMidUnload) {
        // The next backend's first settle to IDLE is not the end of that unload.
        step(backend, AmsAction::UNLOADING);
        ams.clear_backends();
        auto* next = install_probe();
        step(next, AmsAction::HEATING);
        step(next, AmsAction::IDLE);
    } else {
        step(backend, AmsAction::UNLOADING);
        step(backend, AmsAction::IDLE);
        REQUIRE(armed());
        if (cause == Cause::FilamentBack) {
            backend->report_loaded(true);
            ams.sync_from_backend();
        } else if (cause == Cause::Expired) {
            // An idle unload leaves nothing loaded, so only the time bound ends it.
            AmsStateTestAccess::age_post_unload_runout_grace(
                ams, AmsStateTestAccess::grace_window() + std::chrono::seconds(1));
            CHECK_FALSE(ams.post_unload_runout_grace_armed());
        } else {
            ams.clear_backends();
        }
    }

    CHECK_FALSE(ams.consume_post_unload_runout_grace());
    CHECK_FALSE(armed()); // expiry clears, it does not just report

    ams.clear_backends();
}

// PrintStatusWidget takes the one shot only past every gate that would show nothing anyway.

namespace {

/// A basic runout-sensor printer: no AMS backend, one RUNOUT-roled sensor.
/// That shape makes has_real_runout() true (no lane to scope against) and
/// should_show_runout_modal() true (no AMS), and leaves the backend suppression
/// gate inert — so the guard chain runs all the way down to the grace.
class IdleRunoutGraceFixture : public LVGLTestFixture {
  public:
    IdleRunoutGraceFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        helix::PanelWidgetManager::instance().init_widget_subjects();
        helix::print_status_model_init_subjects();

        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());

        get_printer_state().init_subjects(false);
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();

        auto& fsm = FilamentSensorManager::instance();
        PostUnloadGraceTestAccess::reset(fsm);
        fsm.set_master_enabled(true);
        discover_filament_sensors(fsm, {SENSOR});
        fsm.set_role(SENSOR, static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
        // Empty with no earlier filament reading: an empty sensor that was
        // reported loaded first is a hand-pull, which the idle check settles
        // before it reaches the grace.
        fsm.update_from_status(sensor_status(false));
        PostUnloadGraceTestAccess::clear_startup_grace(fsm);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE_FALSE(fsm.is_in_startup_grace_period());
        REQUIRE(fsm.has_real_runout());
        REQUIRE(get_runtime_config()->should_show_runout_modal());
    }

    ~IdleRunoutGraceFixture() override {
        set_moonraker_api(previous_api_);
        AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    /// Drive the real input. PrintStatusWidget's idle-runout gate reads
    /// print_lifecycle, which is republished from update_from_status(); writing
    /// print_state_enum by hand leaves the lifecycle stale and the gate never
    /// re-evaluates, so the assertion would fail as if the guard were missing.
    static void set_print_state(PrintJobState s) {
        helix::test::set_wire_state(get_printer_state(), s);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static constexpr const char* SENSOR = "filament_switch_sensor runout_sensor";

    static nlohmann::json sensor_status(bool detected) {
        return nlohmann::json{{SENSOR, {{"filament_detected", detected}, {"enabled", true}}}};
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(IdleRunoutGraceFixture,
                 "An unload's grace covers every Print Status copy on the home screen",
                 "[runout][grace][print_status_widget]") {
    AmsStateTestAccess::arm_post_unload_runout_grace(AmsState::instance());
    set_print_state(PrintJobState::STANDBY);

    PrintStatusWidget first("print_status");
    PrintStatusWidget second("print_status_2");
    PrintStatusWidgetTestAccess::check_idle_runout(first);
    PrintStatusWidgetTestAccess::check_idle_runout(second);

    CHECK_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(first));
    CHECK_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(second));
    // The pass spends the grace.
    CHECK_FALSE(AmsState::instance().consume_post_unload_runout_grace());
}

TEST_CASE_METHOD(IdleRunoutGraceFixture,
                 "A print, or a start in progress, does not burn the unload's grace",
                 "[runout][grace][print_status_widget][print_state]") {
    struct RetirePreparing {
        ~RetirePreparing() {
            auto& ps = get_printer_state();
            if (ps.print_state().has_preparing_job()) {
                ps.print_state().retire_preparing(PreparingExit::Superseded);
            }
            ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
    } retire;
    auto& ams = AmsState::instance();
    AmsStateTestAccess::arm_post_unload_runout_grace(ams);

    // The wire says standby through a host-side pre-print block; the lifecycle says Preparing.
    const bool preparing = GENERATE(false, true);
    CAPTURE(preparing);
    if (preparing) {
        set_print_state(PrintJobState::STANDBY);
        auto& ps = get_printer_state();
        ps.print_state().begin_preparing(PrintJobRef{"chosen.gcode", "", ""});
        ps.print_state().set_print_start_state(PrintStartPhase::HOMING, "", 0);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(ps.print_state().get_print_job_state() == PrintJobState::STANDBY);
        REQUIRE(ps.print_state().get_print_lifecycle() == PrintState::Preparing);
    } else {
        set_print_state(PrintJobState::PRINTING);
    }

    PrintStatusWidget widget("print_status");
    PrintStatusWidgetTestAccess::check_idle_runout(widget);

    CHECK_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(widget));
    CHECK(ams.consume_post_unload_runout_grace());
}

TEST_CASE_METHOD(IdleRunoutGraceFixture, "An already-shown modal does not burn the grace",
                 "[runout][grace][print_status_widget]") {
    auto& ams = AmsState::instance();
    AmsStateTestAccess::arm_post_unload_runout_grace(ams);
    set_print_state(PrintJobState::STANDBY);

    PrintStatusWidget widget("print_status");
    // The dialog is already on screen; this call has nothing to do. Spending the
    // one-shot here would leave the next deliberate unload unprotected.
    PrintStatusWidgetTestAccess::set_runout_modal_shown(widget, true);
    PrintStatusWidgetTestAccess::check_idle_runout(widget);

    CHECK(ams.consume_post_unload_runout_grace());
}
