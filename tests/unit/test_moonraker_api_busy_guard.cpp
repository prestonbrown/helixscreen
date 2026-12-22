// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_api_busy_guard.cpp
 * @brief Tests for the discretionary-gcode busy guard while homing/probing.
 *
 * A blocking non-print operation (G28, BED_MESH_CALIBRATE, QGL, PROBE_ACCURACY,
 * manual probe) holds Klipper's single-threaded gcode lock. The guard splits
 * discretionary gcode two ways (#1108):
 *   - Physical MOVES (jog/home) are REFUSED — a jog that fires minutes late is
 *     dangerous. This is the motion API's whole job and the controls API refuses
 *     a raw move too.
 *   - Benign fan/temp/LED are QUEUED fire-and-forget (they run harmlessly when the
 *     lock frees, like every other frontend), with a single "busy — will run when
 *     ready" toast per blocking episode instead of a per-command timeout.
 * Recovery/homing/probe-control and macros are never discretionary, so they pass,
 * and nothing is blocked during a real file print.
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/print_start_phase.h"
#include "../../include/printer_state.h"
#include "../busy_guard_fixture.h"
#include "printer_calibration_state.h"
#include "printer_print_state.h"

#include <functional>
#include <iterator>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class BusyGuardApiFixture : public helix::BusyGuardFixture {};

/// Stage the print-start phase the way a live collector publish would (the
/// subject write is what is_in_print_start() reads).
void set_print_start_phase(PrinterState& state, PrintStartPhase phase) {
    lv_subject_set_int(state.print_state().get_print_start_phase_subject(),
                       static_cast<int>(phase));
}

} // namespace

// Which commands run, queue or are refused (#1108, #1129)

// Queued is its own outcome: a caller that opted in hears on_queued, and on_success
// stays for "the printer did it". A move is never queued: a jog that fires minutes
// late can crash the toolhead.
namespace {

enum class Busy { Idle, Homing, ManualProbe, Printing, Paused, PrintStart, AfterStart, OwnJog };
enum class Cmd { Script, SetLed, SetTemperature };
enum class Outcome { Run, Queued, Refused };

struct GuardRow {
    const char* name;
    Busy printer;
    Cmd cmd;
    const char* script;
    Outcome outcome;
    bool wants_queued = true;
    bool bypass = false;
};

constexpr const char* kFan = "M106 S255";
constexpr const char* kLed = "SET_LED LED=my_leds RED=1.00 GREEN=1.00 BLUE=1.00 SYNC=0 TRANSMIT=1";
constexpr const char* kHeat = "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=200";
constexpr const char* kMove = "G0 X10 F3000";

const GuardRow kGuardRows[] = {
    {"fan while homing", Busy::Homing, Cmd::Script, kFan, Outcome::Queued},
    {"temperature in a manual probe", Busy::ManualProbe, Cmd::Script, "M104 S200", Outcome::Queued},
    {"LED script while homing", Busy::Homing, Cmd::Script, kLed, Outcome::Queued},
    {"set_led() while homing", Busy::Homing, Cmd::SetLed, "", Outcome::Queued},
    // Cooldown's shape: on_success says "Heaters off", so nothing may fire.
    {"no on_queued asked for", Busy::Homing, Cmd::Script,
     "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0", Outcome::Queued, false},
    {"move while homing", Busy::Homing, Cmd::Script, kMove, Outcome::Refused},
    {"fan while idle", Busy::Idle, Cmd::Script, kFan, Outcome::Run},
    {"LED while idle", Busy::Idle, Cmd::Script, kLed, Outcome::Run},
    {"fan while printing", Busy::Printing, Cmd::Script, kFan, Outcome::Run},
    {"fan while paused", Busy::Paused, Cmd::Script, kFan, Outcome::Run},
    // The START macro holds the gcode lock while print_stats already says PRINTING.
    {"heater in print start", Busy::PrintStart, Cmd::Script, kHeat, Outcome::Queued},
    {"set_temperature() in print start", Busy::PrintStart, Cmd::SetTemperature, "", Outcome::Queued,
     false},
    {"move in print start", Busy::PrintStart, Cmd::Script, kMove, Outcome::Refused},
    {"heater after print start", Busy::AfterStart, Cmd::Script, kHeat, Outcome::Run},
    // The print-launch block's on_success is what starts the job.
    {"print launch bypasses the gate", Busy::PrintStart, Cmd::Script, kHeat, Outcome::Run, true,
     true},
    {"M112 while homing", Busy::Homing, Cmd::Script, "M112", Outcome::Run},
    {"ACCEPT in a manual probe", Busy::ManualProbe, Cmd::Script, "ACCEPT", Outcome::Run},
    // idle_timeout says Printing during our own jog too.
    {"fan during the app's own jog", Busy::OwnJog, Cmd::Script, kFan, Outcome::Run},
};

} // namespace

TEST_CASE_METHOD(BusyGuardApiFixture, "the busy guard runs, queues or refuses each command",
                 "[busy_guard][mock][led]") {
    const GuardRow& row = kGuardRows[GENERATE(range(size_t{0}, std::size(kGuardRows)))];
    CAPTURE(row.name);
    switch (row.printer) {
    case Busy::Idle:
        break;
    case Busy::Homing:
        set_idle_printing(true);
        break;
    case Busy::ManualProbe:
        set_manual_probe(true); // idle_timeout can bounce to Ready between TESTZ
        break;
    case Busy::Printing:
    case Busy::Paused:
        set_idle_printing(true);
        set_print_state(row.printer == Busy::Paused ? PrintJobState::PAUSED
                                                    : PrintJobState::PRINTING);
        break;
    case Busy::PrintStart:
    case Busy::AfterStart:
        set_print_state(PrintJobState::PRINTING);
        set_print_start_phase(state, row.printer == Busy::PrintStart ? PrintStartPhase::HOMING
                                                                     : PrintStartPhase::IDLE);
        REQUIRE_FALSE(state.is_external_blocking_operation_active());
        break;
    case Busy::OwnJog:
        set_idle_printing(true);
        state.app_motion_activity().note_sent(
            state.calibration_state().idle_timeout_busy().printing_since() -
            std::chrono::milliseconds(100));
        break;
    }

    int success_calls = 0;
    int queued_calls = 0;
    const auto on_success = [&success_calls] { ++success_calls; };
    const auto on_error = [this](const MoonrakerError& err) { error_cb(err); };
    std::function<void()> on_queued;
    if (row.wants_queued) {
        on_queued = [&queued_calls] { ++queued_calls; };
    }
    switch (row.cmd) {
    case Cmd::Script:
        api->execute_gcode(row.script, on_success, on_error, 0, false, on_queued, true, row.bypass);
        break;
    case Cmd::SetLed:
        api->set_led("my_leds", 1.0, 0.5, 0.25, 0.0, on_success, on_error, on_queued);
        break;
    case Cmd::SetTemperature:
        api->set_temperature("extruder", 200.0, on_success, on_error);
        break;
    }

    CHECK(success_calls == (row.outcome == Outcome::Run ? 1 : 0));
    CHECK(queued_calls == (row.outcome == Outcome::Queued && row.wants_queued ? 1 : 0));
    CHECK(error_called == (row.outcome == Outcome::Refused));
    if (row.outcome == Outcome::Refused) {
        CHECK(captured_error.type == MoonrakerErrorType::NOT_READY);
        CHECK(mock_client.gcode_script_history().empty());
    } else {
        CHECK(mock_client.last_send_method() == "printer.gcode.script");
        CHECK(mock_client.gcode_script_history().size() == 1);
    }
    if (row.printer == Busy::OwnJog) {
        state.app_motion_activity().note_done();
    }
}

TEST_CASE_METHOD(BusyGuardApiFixture,
                 "busy-queue toast latch holds through a print-start episode and re-arms after",
                 "[busy_guard][mock]") {
    set_print_state(PrintJobState::PRINTING);
    set_print_start_phase(state, PrintStartPhase::BED_MESH);

    // First benign command of the episode claims the once-per-episode toast.
    api->execute_gcode("M106 S128", nullptr, [this](const MoonrakerError& err) { error_cb(err); });
    CHECK_FALSE(error_called);
    CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

    // Status keeps flowing while the START macro is still inside the gcode lock.
    // print_stats PRINTING keeps the composite blocking predicate clear, so the
    // latch must key on the print-start arm here or it re-arms mid-episode and
    // every status tick buys back a toast.
    state.update_from_status(nlohmann::json{{"idle_timeout", {{"state", "Printing"}}}});
    CHECK(state.print_state().is_in_print_start());
    CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

    // The collector stops, the phase returns to IDLE, and the next status update
    // re-arms the latch so a later episode can announce itself again.
    set_print_start_phase(state, PrintStartPhase::IDLE);
    state.update_from_status(nlohmann::json{{"idle_timeout", {{"state", "Printing"}}}});
    CHECK_FALSE(state.print_state().is_in_print_start());
    CHECK(state.calibration_state().claim_busy_queue_toast());
}

TEST_CASE_METHOD(BusyGuardApiFixture,
                 "silent discretionary send during print start leaves the busy toast unclaimed",
                 "[busy_guard][mock][led]") {
    // LedAutoState applies the state theme on every print-state change, so its
    // SET_LED lands inside the gate's window at every print start. It is not a
    // user command, and the #1108 toast exists to explain one — a silent send
    // must neither show nor claim the once-per-episode latch.
    set_print_state(PrintJobState::PRINTING);
    set_print_start_phase(state, PrintStartPhase::HOMING);
    REQUIRE(state.print_state().is_in_print_start());

    api->execute_gcode("SET_LED LED=my_leds RED=1.0 GREEN=1.0 BLUE=1.0 SYNC=0 TRANSMIT=1", nullptr,
                       nullptr, /*timeout_ms=*/0, /*silent=*/true);

    // Fire-and-forget to Klipper, but the toast latch is still armed: this claim
    // succeeds only because the silent send took nothing.
    REQUIRE(mock_client.last_send_method() == "printer.gcode.script");
    CHECK(state.calibration_state().claim_busy_queue_toast());
}

// The refusal reason survives all the way to the user-facing string

TEST_CASE("MoonrakerError::user_message prefers a populated message for NOT_READY",
          "[busy_guard][errors]") {
    // user_message() must check `message` BEFORE falling back to the type-based
    // string, or every guard's specific reason is replaced by the generic
    // "wait for initialization" text, which is wrong for a transient blocking op
    // the user should just retry.
    MoonrakerError busy;
    busy.type = MoonrakerErrorType::NOT_READY;
    busy.message = "Printer is busy — try again in a moment";
    CHECK(busy.user_message() == "Printer is busy — try again in a moment");

    MoonrakerError homing;
    homing.type = MoonrakerErrorType::NOT_READY;
    homing.message = "Homing is disabled while a print is in progress";
    CHECK(homing.user_message() == "Homing is disabled while a print is in progress");

    // An empty message still falls back to the generic type text.
    MoonrakerError bare;
    bare.type = MoonrakerErrorType::NOT_READY;
    CHECK(bare.user_message() == "Printer is not ready. Please wait for initialization.");

    // TIMEOUT / CONNECTION_LOST deliberately keep their curated type text: their
    // `message` fields carry diagnostic detail ("WebSocket connection lost"),
    // which is jargon beside the friendly string.
    CHECK(MoonrakerError::connection_lost("printer.gcode.script").user_message() ==
          "Connection to printer lost.");
    CHECK(MoonrakerError::timeout("printer.gcode.script", 30000).user_message() ==
          "Request timed out. The printer may be busy.");
}

TEST_CASE_METHOD(BusyGuardApiFixture, "a jog is refused while homing or in print start",
                 "[busy_guard][mock][motion][motion_guard]") {
    // move_axis sends a wrapped relative move ("G91\nG0 X..\nG90"), refused whole.
    auto jog = [this]() {
        error_called = false;
        api->motion().move_axis('X', 10.0, 3000.0, nullptr,
                                [this](const MoonrakerError& err) { error_cb(err); });
    };

    set_idle_printing(true);
    jog();
    CHECK(error_called);
    CHECK(captured_error.type == MoonrakerErrorType::NOT_READY);
    set_idle_printing(false);

    set_print_state(PrintJobState::PRINTING);
    set_print_start_phase(state, PrintStartPhase::HOMING);
    jog();
    CHECK(error_called);
    CHECK(captured_error.type == MoonrakerErrorType::NOT_READY);
    CHECK(mock_client.gcode_script_history().empty());

    set_print_start_phase(state, PrintStartPhase::IDLE);
    jog();
    CHECK_FALSE(error_called);
    CHECK_FALSE(mock_client.gcode_script_history().empty());
}

// Self-busy comes from episode ownership alone

namespace {

/// Re-observe idle_timeout going high @p ago, as a status frame would have.
IdleTimeoutBusy::clock::time_point observe_episode_start(PrinterState& state,
                                                         std::chrono::milliseconds ago) {
    auto& busy = state.calibration_state().idle_timeout_busy();
    const auto start = IdleTimeoutBusy::clock::now() - ago;
    busy.set_printing(false, start);
    busy.set_printing(true, start);
    return start;
}

} // namespace

TEST_CASE_METHOD(BusyGuardApiFixture, "busy refusal reaches the user as the busy reason",
                 "[busy_guard][mock][motion][errors]") {
    // The jog is refused in every case; only another client's command is
    // named as such, with how long it has run.
    set_print_state(PrintJobState::STANDBY);
    set_idle_printing(true);
    observe_episode_start(state, std::chrono::seconds(45));
    const std::string generic = "Printer is busy — try again in a moment";
    auto jog = [this]() {
        error_called = false;
        api->motion().move_axis('X', 10.0, 3000.0, nullptr,
                                [this](const MoonrakerError& err) { error_cb(err); });
        REQUIRE(error_called);
        return captured_error.user_message();
    };

    SECTION("the episode is another client's") {
        const std::string other =
            "Another client has been running a command for 45s — try again when it finishes";
        CHECK(jog() == other);
        CHECK(captured_error.message == other); // the log line reads the same
    }
    SECTION("a manual probe holds the printer") {
        set_manual_probe(true);
        CHECK(jog() == generic);
        set_manual_probe(false);
    }
    SECTION("a print is starting") {
        set_print_start_phase(state, PrintStartPhase::HOMING);
        CHECK(jog() == generic);
        set_print_start_phase(state, PrintStartPhase::IDLE);
    }
    SECTION("this screen's own silent macro is running") {
        // Happy Hare's G28 and MMU_LOAD go out silent from the filament op.
        state.app_macro_activity().note_sent();
        CHECK(jog() == generic);
        state.app_macro_activity().note_done();
    }
    SECTION("this screen started the episode") {
        const auto start = observe_episode_start(state, std::chrono::seconds(5));
        state.app_command_episode().note_untracked_send(start - std::chrono::milliseconds(100));
        CHECK(jog() == generic);
    }
}

TEST_CASE_METHOD(BusyGuardApiFixture,
                 "chained jogs into an external episode are refused once it settles",
                 "[busy_guard][mock][motion][1108]") {
    // A bed mesh started elsewhere 1.2 s ago. A Z nudge at +0.5 s went out while
    // the guard was still settling and sits queued behind the mesh, unacked;
    // every later nudge lands while it is still in flight.
    set_idle_printing(true);
    set_print_state(PrintJobState::STANDBY);
    const auto start = observe_episode_start(state, std::chrono::milliseconds(1200));
    state.app_motion_activity().note_sent(start + std::chrono::milliseconds(500));
    REQUIRE(state.app_motion_activity().recently_active());

    for (int nudge = 0; nudge < 3; ++nudge) {
        INFO("nudge " << nudge);
        error_called = false;
        api->motion().move_axis('Z', 0.1, 600.0, nullptr,
                                [this](const MoonrakerError& err) { error_cb(err); });
        CHECK(error_called);
    }
    CHECK(mock_client.gcode_script_history().empty());
}

TEST_CASE_METHOD(BusyGuardApiFixture, "the app's own jog episode passes the jogs that follow",
                 "[busy_guard][mock][motion]") {
    // The first jog went out just before idle_timeout was seen going high.
    set_idle_printing(true);
    set_print_state(PrintJobState::STANDBY);
    const auto start = observe_episode_start(state, std::chrono::milliseconds(1200));
    state.app_motion_activity().note_sent(start - std::chrono::milliseconds(100));

    SECTION("a jog button held down") {
        state.app_motion_activity().note_done(start + std::chrono::milliseconds(20));
        for (int jog = 0; jog < 5; ++jog) {
            INFO("jog " << jog);
            const size_t sent_before = mock_client.gcode_script_history().size();
            api->motion().move_axis('X', 1.0, 3000.0, nullptr,
                                    [this](const MoonrakerError& err) { error_cb(err); });
            CHECK(mock_client.gcode_script_history().size() > sent_before);
        }
        CHECK_FALSE(error_called);
    }

    SECTION("a jog right after the app's own move completes, before idle_timeout clears") {
        state.app_motion_activity().note_done(IdleTimeoutBusy::clock::now() -
                                              std::chrono::milliseconds(50));
        api->motion().move_axis('Y', 1.0, 3000.0, nullptr,
                                [this](const MoonrakerError& err) { error_cb(err); });
        CHECK_FALSE(error_called);
        CHECK_FALSE(mock_client.gcode_script_history().empty());
    }
}

TEST_CASE_METHOD(BusyGuardApiFixture,
                 "a jog stuck behind someone else's gcode disowns the app's episode",
                 "[busy_guard][mock][motion][1108]") {
    // The app's jog started the episode 4 s ago and acked. A later jog has sat
    // unacked for 2.5 s: Klipper is running someone else's command, so the
    // busy-ness is not the app's.
    set_idle_printing(true);
    set_print_state(PrintJobState::STANDBY);
    const auto start = observe_episode_start(state, std::chrono::seconds(4));
    state.app_motion_activity().note_sent(start - std::chrono::milliseconds(100));
    state.app_motion_activity().note_done(start - std::chrono::milliseconds(80));
    state.app_motion_activity().note_sent(IdleTimeoutBusy::clock::now() -
                                          std::chrono::milliseconds(2500));

    api->motion().move_axis('Z', 0.1, 600.0, nullptr,
                            [this](const MoonrakerError& err) { error_cb(err); });
    CHECK(error_called);
    CHECK(mock_client.gcode_script_history().empty());
}

TEST_CASE_METHOD(BusyGuardApiFixture,
                 "a housekeeping burst that the app's fast jogs keep up passes the next jog",
                 "[busy_guard][mock][motion]") {
    // A delayed_gcode burst set idle_timeout high 1.2 s ago. A jog at +0.3 s
    // went out before anything settled and keeps the flag up.
    set_idle_printing(true);
    set_print_state(PrintJobState::STANDBY);
    const auto start = observe_episode_start(state, std::chrono::milliseconds(1200));
    state.app_motion_activity().note_sent(start + std::chrono::milliseconds(300));

    SECTION("the jog acked at once: Klipper was free, the episode is the app's") {
        state.app_motion_activity().note_done(start + std::chrono::milliseconds(310));
        api->motion().move_axis('X', 1.0, 3000.0, nullptr,
                                [this](const MoonrakerError& err) { error_cb(err); });
        CHECK_FALSE(error_called);
        CHECK_FALSE(mock_client.gcode_script_history().empty());
    }

    SECTION("the jog never acked: it is queued behind someone else's command") {
        api->motion().move_axis('X', 1.0, 3000.0, nullptr,
                                [this](const MoonrakerError& err) { error_cb(err); });
        CHECK(error_called);
        CHECK(mock_client.gcode_script_history().empty());
    }
}

TEST_CASE_METHOD(BusyGuardApiFixture,
                 "a held jog into a housekeeping burst is adopted once the jog in flight acks",
                 "[busy_guard][mock][motion]") {
    // Hold-to-jog repeats every 150 ms without waiting for acks, so the first
    // ask after SETTLE can find the previous repeat still in flight.
    set_idle_printing(true);
    set_print_state(PrintJobState::STANDBY);
    const auto start = observe_episode_start(state, std::chrono::milliseconds(1200));
    state.app_motion_activity().note_sent(start + std::chrono::milliseconds(300));
    state.app_motion_activity().note_done(start + std::chrono::milliseconds(310));
    state.app_motion_activity().note_sent(IdleTimeoutBusy::clock::now() -
                                          std::chrono::milliseconds(50));

    // Undecided while that repeat is in flight...
    api->motion().move_axis('X', 1.0, 3000.0, nullptr,
                            [this](const MoonrakerError& err) { error_cb(err); });
    REQUIRE(error_called);

    // ...and the app's once it acks promptly.
    state.app_motion_activity().note_done();
    error_called = false;
    api->motion().move_axis('X', 1.0, 3000.0, nullptr,
                            [this](const MoonrakerError& err) { error_cb(err); });
    CHECK_FALSE(error_called);
    CHECK_FALSE(mock_client.gcode_script_history().empty());
}
