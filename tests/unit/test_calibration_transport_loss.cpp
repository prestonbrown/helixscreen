// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_calibration_transport_loss.cpp
 * @brief A dropped WebSocket (or an RPC timeout a slow calibration outlived)
 *        is the transport vanishing, not the printer's opinion of the macro
 *        (prestonbrown/helixscreen#1543).
 *
 * Every calibration collector must absorb TIMEOUT/CONNECTION_LOST, keep its
 * notify_gcode_response handler registered, and let the result lines (or the
 * busy->idle follow-up) complete the run. Anything carrying Klipper's own
 * complaint is still terminal.
 */

#include "ui_update_queue.h"

#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "calibration_types.h"
#include "connection_state.h"
#include "i_moonraker_sub_apis.h"
#include "moonraker_advanced_api.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "operation_timeout_guard.h"
// timer_can_still_fire() reads lv_timer_t::timer_cb/repeat_count, which the
// public header keeps opaque.
#include "lib/lvgl/src/misc/lv_timer_private.h"
#include "printer_state.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

struct TransportLossFixture : public LVGLUITestFixture {
    TransportLossFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state().init_subjects(false);
        // The drivers arm the follow-up against the GLOBAL printer state's
        // idle subject — initialize it too, or the arm silently no-ops there.
        get_printer_state().init_subjects(false);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state());
    }

    ~TransportLossFixture() override {
        api_.reset();
        UpdateQueue::instance().drain();
    }

    /// Drain everything the driver queued, including work that queues more work.
    /// UpdateQueue::process_pending() drains a snapshot, so each hop costs one
    /// tick: the arm is one, an observer report is another, and handing the
    /// owner its terminal answer is a third. Bounded, so a callback that
    /// re-queues forever fails the case on its own assertion instead of
    /// spinning here. The real sleep is what lets the mock's WebSocket thread
    /// deliver in the first place.
    void settle() {
        for (int tick = 0; tick < 6; ++tick) {
            UpdateQueue::instance().drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    /// Run the armed idle-fallback backstop now. Its real budget is 5-20
    /// minutes of virtual time; OperationTimeoutGuard::pending_timer() is the
    /// seam for running the handler the driver installed without waiting it out.
    /// @return false when nothing is armed, so a case cannot assert against a
    ///         timer that was never there.
    bool fire_backstop() {
        return fire_guard(helix::calibration::armed_idle_backstop());
    }

    /// Run the armed grace window now. Advancing the clock instead would race
    /// the mock printer's own PID simulation, which emits its result at virtual
    /// t=3000ms — exactly the grace budget.
    bool fire_grace() {
        return fire_guard(helix::calibration::armed_idle_grace());
    }

    bool fire_guard(OperationTimeoutGuard* guard) {
        if (!guard) {
            return false;
        }
        lv_timer_t* timer = guard->pending_timer();
        if (!timer) {
            return false;
        }
        lv_timer_set_period(timer, 1);
        lv_timer_ready(timer);
        process_lvgl(20);
        settle();
        return true;
    }

    MoonrakerClientMock mock_client_;
    std::unique_ptr<MoonrakerAPI> api_;

    std::atomic<bool> success_{false};
    std::atomic<bool> error_{false};
    std::string captured_error_;
};

/// The follow-up arms against the GLOBAL printer state's idle subject — the
/// one the driver reads (get_printer_state()), not the per-fixture state.
lv_subject_t* global_idle_subject() {
    return get_printer_state().calibration_state().get_idle_timeout_printing_subject();
}

/// True when @p timer is still in LVGL's timer list AND still able to fire.
/// Compares pointers only, never dereferencing a timer it did not find linked.
/// A cancel that neuters instead of unlinking (lv_timer_cancel_safe, used
/// widely elsewhere) leaves a listed entry with a null callback, so liveness is
/// the callback and the repeat count, not mere presence in the list.
bool timer_can_still_fire(lv_timer_t* timer) {
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
        if (t == timer) {
            return t->timer_cb != nullptr && t->repeat_count != 0;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(TransportLossFixture, "PID absorbs CONNECTION_LOST and still delivers the result",
                 "[calibration][transport][1543]") {
    mock_client_.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                   "Connection to printer lost", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    // The socket dropped: not a failure, and the collector must still be there.
    REQUIRE_FALSE(error_.load());

    mock_client_.dispatch_gcode_response(
        "PID parameters: pid_Kp=73.517 pid_Ki=1.132 pid_Kd=1194.093");
    settle();

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture, "MPC absorbs CONNECTION_LOST and still delivers the result",
                 "[calibration][transport][1543]") {
    mock_client_.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                   "Connection to printer lost", "MPC_CALIBRATE");

    api_->advanced().start_mpc_calibrate(
        "extruder", 200, 0,
        [this](const MoonrakerAdvancedAPI::MPCResult&) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    REQUIRE_FALSE(error_.load());

    mock_client_.dispatch_gcode_response("Finished MPC calibration heater=extruder");
    mock_client_.dispatch_gcode_response("block_heat_capacity=18.5432 [J/K]");
    mock_client_.dispatch_gcode_response("sensor_responsiveness=0.123456 [K/s/K]");
    mock_client_.dispatch_gcode_response("ambient_transfer=0.078901 [W/K]");
    settle();

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "Screws tilt absorbs CONNECTION_LOST and completes on the busy->idle edge",
                 "[calibration][transport][1543]") {
    get_printer_state().init_subjects(false);
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1); // the probe run holds the printer busy

    mock_client_.force_next_gcode_error_after_send(
        MoonrakerErrorType::CONNECTION_LOST, "Connection to printer lost", "SCREWS_TILT_CALCULATE");

    api_->advanced().calculate_screws_tilt(
        [this](const std::vector<ScrewTiltResult>& results) {
            CAPTURE(results.size());
            REQUIRE_FALSE(results.empty());
            success_.store(true);
        },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    REQUIRE_FALSE(error_.load());

    // Result lines arriving while the socket was down are what the collector
    // has; the idle edge is the definitive completion signal for this driver.
    mock_client_.dispatch_gcode_response("// front_left (base) : x=-5.0, y=30.0, z=2.48750");
    settle();
    lv_subject_set_int(idle, 0); // macro finished, socket restored
    settle();

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "Bed mesh absorbs CONNECTION_LOST and completes from its markers",
                 "[calibration][transport][1543]") {
    mock_client_.force_next_gcode_error_after_send(
        MoonrakerErrorType::CONNECTION_LOST, "Connection to printer lost", "BED_MESH_CALIBRATE");

    api_->advanced().start_bed_mesh_calibrate(
        IAdvancedAPI::BedMeshCommand{/*script=*/"BED_MESH_CALIBRATE", /*self_prepares=*/true},
        [](int, int) {}, [this]() { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        },
        /*expected_probes=*/0, /*probe_samples=*/1);

    settle();
    REQUIRE_FALSE(error_.load());

    mock_client_.dispatch_gcode_response("Mesh Bed Leveling Complete");
    settle();

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "Input shaper absorbs CONNECTION_LOST instead of blaming the wiring",
                 "[calibration][transport][1543]") {
    mock_client_.force_next_gcode_error_after_send(
        MoonrakerErrorType::CONNECTION_LOST, "Connection to printer lost", "SHAPER_CALIBRATE");

    api_->advanced().start_resonance_test(
        'X', [](int, ShaperCalibrationPhase, float) {},
        [this](const InputShaperResult&) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    REQUIRE_FALSE(error_.load());
    REQUIRE(captured_error_.empty());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "Noise check absorbs CONNECTION_LOST instead of failing fast",
                 "[calibration][transport][1543]") {
    mock_client_.force_next_gcode_error_after_send(
        MoonrakerErrorType::CONNECTION_LOST, "Connection to printer lost", "MEASURE_AXES_NOISE");

    api_->advanced().measure_axes_noise([this](float) { success_.store(true); },
                                        [this](const MoonrakerError& err) {
                                            captured_error_ = err.message;
                                            error_.store(true);
                                        });

    settle();
    REQUIRE_FALSE(error_.load());
    REQUIRE(captured_error_.empty());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "A JSON-RPC error is still terminal after the transport policy",
                 "[calibration][transport][1543]") {
    // Klipper's own complaint must keep failing fast — the absorb path exists
    // for a vanished transport, not for a rejection.
    mock_client_.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR,
                                        "Heater extruder not configured", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "extruder", 200, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    REQUIRE(error_.load());
    REQUIRE_FALSE(success_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "Line-driven collectors fail honestly after the edge grace window",
                 "[calibration][transport][1543]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1); // in-flight macro holds the printer busy

    mock_client_.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                   "Connection to printer lost", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    REQUIRE_FALSE(error_.load());

    // The socket comes back with no result lines behind it: idle edge, and the
    // collector waits out the grace window before concluding the results were
    // lost.
    lv_subject_set_int(idle, 0);
    settle();
    REQUIRE_FALSE(error_.load()); // grace still running

    REQUIRE(fire_grace());

    REQUIRE(error_.load());
    REQUIRE_FALSE(success_.load());
    REQUIRE(captured_error_.find("result unavailable") != std::string::npos);
}

TEST_CASE_METHOD(TransportLossFixture,
                 "A result line inside the grace window beats the unavailable answer",
                 "[calibration][transport][1543]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1);

    mock_client_.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                   "Connection to printer lost", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    lv_subject_set_int(idle, 0); // the edge opens the grace window
    settle();
    REQUIRE(helix::calibration::armed_idle_grace() != nullptr);

    // The grace window exists so result lines trailing the edge still land. A
    // line arriving inside it is the printer's own answer and outranks the
    // "result unavailable" the window would otherwise conclude with.
    mock_client_.dispatch_gcode_response(
        "PID parameters: pid_Kp=73.517 pid_Ki=1.132 pid_Kd=1194.093");
    settle();

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());

    // Completion retires the window, so it cannot fire a second answer later.
    REQUIRE_FALSE(fire_grace());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "A result line landing inside the grace window's own callback still wins",
                 "[calibration][transport][1543]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1);

    mock_client_.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                   "Connection to printer lost", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    lv_subject_set_int(idle, 0); // the edge opens the grace window
    settle();

    OperationTimeoutGuard* grace = helix::calibration::armed_idle_grace();
    REQUIRE(grace != nullptr);
    lv_timer_t* grace_timer = grace->pending_timer();
    REQUIRE(grace_timer != nullptr);

    {
        // The freeze stands in for the main thread not having reached its next
        // drain: work the expiry queues is held, work it performs inline is not.
        auto held = helix::ui::UpdateQueue::instance().scoped_freeze("grace-window-tie");

        lv_timer_set_period(grace_timer, 1);
        lv_timer_ready(grace_timer);
        process_lvgl(20);
        REQUIRE_FALSE(error_.load());

        // The result line lands in that window, which is the tie: the printer's
        // own answer outranks the "result unavailable" the expiry is holding.
        mock_client_.dispatch_gcode_response(
            "PID parameters: pid_Kp=73.517 pid_Ki=1.132 pid_Kd=1194.093");
    }
    settle();

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "The backstop calls a still-busy printer unrecovered rather than finished",
                 "[calibration][transport][1543]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1); // the macro is still holding the printer busy

    mock_client_.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                   "Connection to printer lost", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    REQUIRE_FALSE(error_.load());

    // No idle edge ever arrives: the ceiling is the only thing left to answer.
    REQUIRE(fire_backstop());

    REQUIRE(error_.load());
    REQUIRE_FALSE(success_.load());
    REQUIRE(captured_error_.find("still busy") != std::string::npos);
}

TEST_CASE_METHOD(TransportLossFixture,
                 "A PID calibration that keeps reporting cycles outlives the backstop",
                 "[calibration][transport][pid]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1); // a large bed cycling under Kalico's TOLERANCE

    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT, "Request timed out",
                                        "PID_CALIBRATE");
    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });
    settle();
    REQUIRE(helix::calibration::armed_idle_backstop() != nullptr);

    // A cycle lands a second before the backstop would have given up.
    lv_tick_inc(helix::IAdvancedAPI::kPidTimeoutMs - 1000);
    mock_client_.dispatch_gcode_response(
        "// sample:7 pwm:0.2298 asymmetry:0.2052 tolerance:0.0823");
    settle();
    lv_tick_inc(2000);
    lv_timer_handler();
    settle();
    REQUIRE_FALSE(error_.load());

    // Then the cycles stop: a whole window with no report is a stall.
    lv_tick_inc(helix::IAdvancedAPI::kPidTimeoutMs);
    lv_timer_handler();
    settle();
    REQUIRE(error_.load());
    CHECK(captured_error_.find("still busy") != std::string::npos);
    CHECK_FALSE(success_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "A mesh that keeps probing outlives its RPC and the backstop",
                 "[calibration][transport][2440]") {
    // A printer whose busy status never reaches us reads idle for the whole mesh.
    const bool busy_reported = GENERATE(true, false);
    CAPTURE(busy_reported);
    lv_subject_set_int(global_idle_subject(), busy_reported ? 1 : 0);

    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    lv_subject_t* link = get_printer_state().network_state().get_printer_connection_state_subject();
    lv_subject_set_int(link, static_cast<int>(ConnectionState::CONNECTED));
    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT, "Request timed out",
                                        "BED_MESH_CALIBRATE");
    api_->advanced().start_bed_mesh_calibrate(
        IAdvancedAPI::BedMeshCommand{/*script=*/"BED_MESH_CALIBRATE", /*self_prepares=*/true},
        [](int, int) {}, [this]() { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        },
        /*expected_probes=*/0, /*probe_samples=*/1);
    // The panel shows a failure; the timeout toast would call a running mesh failed.
    CHECK(mock_client_.last_send_silent());
    settle();
    // An idle report on a live socket starts no countdown.
    REQUIRE(helix::calibration::armed_idle_grace() == nullptr);
    constexpr uint32_t kGapMs = IAdvancedAPI::kSelfPreparedCalibrationTimeoutMs / 5 * 2;
    const auto run_timers_after = [this](uint32_t ms) {
        lv_tick_inc(ms);
        lv_timer_handler();
        settle();
    };

    // The Snapmaker U1's lines, for longer in all than the backstop's window.
    for (const char* line : {"// probe at x: 3.000, y: 3.000 is z=-0.330833",
                             "// probe at x: 25.000, y: 3.000 is z=-0.202500",
                             "// probe at x: 47.000, y: 3.000 is z=-0.152500"}) {
        mock_client_.dispatch_gcode_response(line);
        settle();
        run_timers_after(kGapMs);
        REQUIRE(captured_error_.empty());
        REQUIRE_FALSE(success_.load());
    }

    SECTION("it completes from its own line") {
        mock_client_.dispatch_gcode_response("// Mesh Bed Leveling Complete");
        settle();
        CHECK(success_.load());
        CHECK_FALSE(error_.load());
    }
    if (!busy_reported) {
        SECTION("Klipper stopping ends the wait at once") {
            get_printer_state().set_klippy_state_sync(helix::KlippyState::STARTUP);
            settle();
            CHECK(captured_error_.find("Klipper stopped") != std::string::npos);
        }
        SECTION("a dropped socket leaves only the grace window") {
            lv_subject_set_int(link, static_cast<int>(ConnectionState::DISCONNECTED));
            settle();
            CHECK(fire_grace());
            CHECK(error_.load());
        }
    }
    SECTION("a printer that stops answering is reported") {
        run_timers_after(kGapMs * 3);
        CHECK(error_.load());
        CHECK_FALSE(success_.load());
    }
}

TEST_CASE_METHOD(TransportLossFixture, "The backstop completes a run whose idle edge was missed",
                 "[calibration][transport][1543]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1); // probing, so the follow-up sees the run start

    mock_client_.force_next_gcode_error_after_send(
        MoonrakerErrorType::CONNECTION_LOST, "Connection to printer lost", "BED_MESH_CALIBRATE");

    api_->advanced().start_bed_mesh_calibrate(
        IAdvancedAPI::BedMeshCommand{/*script=*/"BED_MESH_CALIBRATE", /*self_prepares=*/true},
        [](int, int) {}, [this]() { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        },
        /*expected_probes=*/0, /*probe_samples=*/1);

    settle();
    REQUIRE_FALSE(error_.load());

    // The busy->idle transition the outage swallowed: the value moves with no
    // notification behind it, which is the missed edge the backstop re-read
    // exists for.
    idle->value.num = 0;

    REQUIRE(fire_backstop());

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "The backstop refuses to complete a mesh the printer was never seen probing",
                 "[calibration][transport][1543]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 0); // never busy: the socket was already down at send

    mock_client_.force_next_gcode_error_after_send(
        MoonrakerErrorType::CONNECTION_LOST, "Connection to printer lost", "BED_MESH_CALIBRATE");

    api_->advanced().start_bed_mesh_calibrate(
        IAdvancedAPI::BedMeshCommand{/*script=*/"BED_MESH_CALIBRATE", /*self_prepares=*/true},
        [](int, int) {}, [this]() { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        },
        /*expected_probes=*/0, /*probe_samples=*/1);

    settle();
    REQUIRE_FALSE(error_.load());

    REQUIRE(fire_backstop());

    // Completing here would offer to save a mesh that was never probed.
    REQUIRE_FALSE(success_.load());
    REQUIRE(error_.load());
    REQUIRE(captured_error_.find("may not have run") != std::string::npos);
}

TEST_CASE_METHOD(TransportLossFixture,
                 "An armed collector dies with the client instead of outliving it",
                 "[calibration][transport][1543]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1);

    lv_timer_t* backstop_timer = nullptr;

    // A client scoped to this block stands in for the one
    // PrinterSession::tear_down_printer_state() step 18 releases on a printer
    // switch, an add-printer, or a cancelled add-printer wizard. The fixture
    // cannot run the whole 20-step teardown, so this exercises the step that
    // frees the object the armed backstop calls back into.
    {
        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
        MoonrakerAPI api(client, state());
        client.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                 "Connection to printer lost", "PID_CALIBRATE");

        api.advanced().start_pid_calibrate(
            "heater_bed", 60, [this](float, float, float) { success_.store(true); },
            [this](const MoonrakerError& err) {
                captured_error_ = err.message;
                error_.store(true);
            });

        settle();
        // Proves the fallback really armed, so the assertions below are about
        // teardown and not about a backstop that never existed.
        OperationTimeoutGuard* backstop = helix::calibration::armed_idle_backstop();
        REQUIRE(backstop != nullptr);
        backstop_timer = backstop->pending_timer();
        REQUIRE(backstop_timer != nullptr);
        REQUIRE(timer_can_still_fire(backstop_timer));
    }

    settle();
    // The collector's only strong owner is the client's handler map, so
    // releasing the client destroys the collector, and its member guards take
    // the backstop timer and the idle observer with them.
    REQUIRE(helix::calibration::armed_idle_backstop() == nullptr);
    REQUIRE_FALSE(timer_can_still_fire(backstop_timer));

    // Nothing is left to come due, so the wait the backstop was covering ends
    // silently instead of reporting a calibration to a printer that is gone.
    process_lvgl(50);
    settle();
    REQUIRE_FALSE(error_.load());
    REQUIRE_FALSE(success_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "An MPC run that outlives its RPC timeout still reports its result",
                 "[calibration][transport][2160]") {
    // MPC_CALIBRATE moves no toolhead, so idle_timeout never reports Printing
    // while it runs: the printer reads idle for the whole calibration.
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 0);

    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT,
                                        "Request timed out after 20 min", "MPC_CALIBRATE");

    api_->advanced().start_mpc_calibrate(
        "extruder", 255, 3,
        [this](const MoonrakerAdvancedAPI::MPCResult&) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    // The socket stayed up, so no result line can have been lost: an idle
    // printer is no reason to conclude the run ended.
    REQUIRE_FALSE(fire_grace());
    REQUIRE_FALSE(error_.load());

    mock_client_.dispatch_gcode_response("Finished MPC calibration of heater 'extruder'");
    mock_client_.dispatch_gcode_response("block_heat_capacity=19.8449 [J/K]");
    mock_client_.dispatch_gcode_response("sensor_responsiveness=0.0910928 [K/s/K]");
    mock_client_.dispatch_gcode_response("ambient_transfer=0.0994815 [W/K]");
    mock_client_.dispatch_gcode_response(
        "fan_ambient_transfer=0.0994815, 0.141702, 0.155653 [W/K]");
    settle();

    REQUIRE(success_.load());
    REQUIRE_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "After an RPC timeout only the backstop ends a run that never answers",
                 "[calibration][transport][2160]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1);

    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT,
                                        "Request timed out after 20 min", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    lv_subject_set_int(idle, 0);
    settle();
    REQUIRE_FALSE(fire_grace());
    REQUIRE_FALSE(error_.load());

    REQUIRE(fire_backstop());

    REQUIRE(error_.load());
    REQUIRE_FALSE(success_.load());
    // Nothing observed says the printer finished; the answer says only that
    // no result came.
    REQUIRE(captured_error_.find("result unavailable") == std::string::npos);
    REQUIRE(captured_error_.find("no result") != std::string::npos);
}

TEST_CASE_METHOD(TransportLossFixture,
                 "After an RPC timeout the backstop still names a printer that stays busy",
                 "[calibration][transport][2160]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1);

    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT,
                                        "Request timed out after 20 min", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    settle();
    REQUIRE(fire_backstop());

    REQUIRE(error_.load());
    REQUIRE(captured_error_.find("still busy") != std::string::npos);
}

namespace {
void link_up_and_ready() {
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
}
} // namespace

TEST_CASE_METHOD(TransportLossFixture,
                 "After an RPC timeout Klipper leaving READY ends the wait at once",
                 "[calibration][transport][2160]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 0);
    link_up_and_ready();

    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT,
                                        "Request timed out after 60 min", "MPC_CALIBRATE");
    api_->advanced().start_mpc_calibrate(
        "extruder", 255, 3,
        [this](const MoonrakerAdvancedAPI::MPCResult&) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });
    settle();
    REQUIRE_FALSE(error_.load());

    // An e-stop or FIRMWARE_RESTART prints no result line.
    get_printer_state().set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
    settle();

    REQUIRE(error_.load());
    CHECK_FALSE(success_.load());
    CHECK(captured_error_.find("Klipper stopped") != std::string::npos);
}

TEST_CASE_METHOD(TransportLossFixture,
                 "After an RPC timeout a dropped socket hands over to the busy->idle edge",
                 "[calibration][transport][2160]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 1);
    link_up_and_ready();

    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT,
                                        "Request timed out after 20 min", "PID_CALIBRATE");
    api_->advanced().start_pid_calibrate(
        "heater_bed", 60, [this](float, float, float) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });
    settle();
    lv_subject_set_int(idle, 0);
    settle();
    REQUIRE(helix::calibration::armed_idle_grace() == nullptr);

    // Lines sent while the socket is down are lost, so the edge decides again.
    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
    settle();
    lv_subject_set_int(idle, 1);
    settle();
    lv_subject_set_int(idle, 0);
    settle();

    REQUIRE(fire_grace());
    REQUIRE(error_.load());
    CHECK(captured_error_.find("result unavailable") != std::string::npos);
}

TEST_CASE_METHOD(TransportLossFixture,
                 "A socket drop during a timed-out MPC run keeps waiting for its lines",
                 "[calibration][transport][2160]") {
    // MPC_CALIBRATE moves no toolhead: the busy flag reads idle the whole run.
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 0);
    link_up_and_ready();

    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT,
                                        "Request timed out after 60 min", "MPC_CALIBRATE");
    api_->advanced().start_mpc_calibrate(
        "extruder", 255, 3,
        [this](const MoonrakerAdvancedAPI::MPCResult&) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });
    settle();

    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
    settle();
    REQUIRE_FALSE(fire_grace());
    REQUIRE_FALSE(error_.load());

    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    mock_client_.dispatch_gcode_response("Finished MPC calibration of heater 'extruder'");
    mock_client_.dispatch_gcode_response("block_heat_capacity=19.8449 [J/K]");
    mock_client_.dispatch_gcode_response("sensor_responsiveness=0.0910928 [K/s/K]");
    mock_client_.dispatch_gcode_response("ambient_transfer=0.0994815 [W/K]");
    mock_client_.dispatch_gcode_response(
        "fan_ambient_transfer=0.0994815, 0.141702, 0.155653 [W/K]");
    settle();
    CHECK(success_.load());
    CHECK_FALSE(error_.load());
}

TEST_CASE_METHOD(TransportLossFixture,
                 "An MPC run that loses its socket waits for its lines, not the idle flag",
                 "[calibration][transport][2160]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 0);
    link_up_and_ready();

    mock_client_.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST,
                                                   "Connection to printer lost", "MPC_CALIBRATE");
    api_->advanced().start_mpc_calibrate(
        "extruder", 255, 3,
        [this](const MoonrakerAdvancedAPI::MPCResult&) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });
    settle();
    REQUIRE_FALSE(fire_grace());
    REQUIRE_FALSE(error_.load());

    // Back online to a Klipper that restarted: no result is coming.
    get_printer_state().set_klippy_state_sync(helix::KlippyState::STARTUP);
    settle();
    REQUIRE(error_.load());
    CHECK(captured_error_.find("Klipper stopped") != std::string::npos);
    CHECK_FALSE(success_.load());
}

TEST_CASE_METHOD(TransportLossFixture, "An MPC start the client refuses to send fails at once",
                 "[calibration][transport][2160]") {
    lv_subject_t* idle = global_idle_subject();
    REQUIRE(idle != nullptr);
    lv_subject_set_int(idle, 0);
    link_up_and_ready();

    // The client refuses inside the send itself (no socket, a full queue):
    // nothing reached Klipper, so nothing will ever answer.
    mock_client_.force_next_gcode_error(MoonrakerErrorType::CONNECTION_LOST, "Not connected",
                                        "MPC_CALIBRATE");
    api_->advanced().start_mpc_calibrate(
        "extruder", 255, 3,
        [this](const MoonrakerAdvancedAPI::MPCResult&) { success_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_.store(true);
        });

    REQUIRE(error_.load());
    CHECK(captured_error_.find("Not connected") != std::string::npos);
    settle();
    CHECK(helix::calibration::armed_idle_backstop() == nullptr);
    CHECK_FALSE(success_.load());
}
