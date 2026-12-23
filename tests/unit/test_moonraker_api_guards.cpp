// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/print_start_phase.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../busy_guard_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// Tests for the discretionary-gcode busy guard while homing/probing.
//
// A blocking non-print operation (G28, BED_MESH_CALIBRATE, QGL, PROBE_ACCURACY,
// manual probe) holds Klipper's single-threaded gcode lock. The guard splits
// discretionary gcode two ways (#1108):
//   - Physical MOVES (jog/home) are REFUSED — a jog that fires minutes late is
//     dangerous. This is the motion API's whole job and the controls API refuses
//     a raw move too.
//   - Benign fan/temp/LED are QUEUED fire-and-forget (they run harmlessly when the
//     lock frees, like every other frontend), with a single "busy — will run when
//     ready" toast per blocking episode instead of a per-command timeout.
// Recovery/homing/probe-control and macros are never discretionary, so they pass,
// and nothing is blocked during a real file print.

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

// Test Fixtures

/**
 * @brief Test fixture for MoonrakerAPI domain operations with mock client
 *
 * Uses MoonrakerClientMock to provide hardware discovery data for testing
 * the domain service operations.
 */
class MoonrakerAPIDomainTestFixture : public LVGLTestFixture {
  public:
    MoonrakerAPIDomainTestFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        // Initialize printer state
        state.init_subjects(false);

        // Connect mock client (required for discovery)
        mock_client.connect("ws://mock/websocket", []() {}, []() {});

        api = std::make_unique<MoonrakerAPI>(mock_client, state);

        // Run discovery, then hand the hardware to the API as Application does
        mock_client.discover_printer(
            [this]() { helix::writable_hardware(*api) = mock_client.hardware(); });
    }

    ~MoonrakerAPIDomainTestFixture() {
        // Drain while `state` is still alive — discover_printer() in the ctor
        // leaves PrinterCapabilitiesState's deferred setters queued (#1166).
        helix::ui::UpdateQueue::instance().drain_until_empty();

        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
};

TEST_CASE_METHOD(MoonrakerAPIDomainTestFixture,
                 "bed-mesh presence reads Klipper's empty mesh as absent",
                 "[bed_mesh][print_start]") {
    std::vector<bool> verdicts;
    api->set_bed_mesh_presence_observer([&verdicts](bool present) { verdicts.push_back(present); });

    mock_client.dispatch_status_update(
        {{"bed_mesh", {{"probed_matrix", {{0.1, 0.2}, {0.3, 0.4}}}}}});
    // What Klipper and Kalico publish after BED_MESH_CLEAR.
    mock_client.dispatch_status_update(
        {{"bed_mesh", {{"probed_matrix", nlohmann::json::array({nlohmann::json::array()})}}}});

    CHECK(verdicts == std::vector<bool>{true, false});
    api->set_bed_mesh_presence_observer(nullptr);
}

// MoonrakerAPI::exclude_object() validation and the G-code it sends
//
// SECURITY CRITICAL: an object name comes from the sliced file, and these keep a
// malicious one from executing arbitrary G-code through EXCLUDE_OBJECT.

namespace {

/// A connected mock client, which records every script sent through it.
class ExcludeObjectFixture : public LVGLTestFixture {
  public:
    ExcludeObjectFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        // Subjects start at SHUTDOWN, and execute_gcode() refuses while halted.
        state.set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
    }

    ~ExcludeObjectFixture() {
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    void exclude(const std::string& name) {
        success_called = false;
        error_called = false;
        captured_error = MoonrakerError();
        mock_client.clear_gcode_script_history();
        api->exclude_object(
            name, [this]() { success_called = true; },
            [this](const MoonrakerError& err) {
                error_called = true;
                captured_error = err;
            });
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

    bool success_called = false;
    bool error_called = false;
    MoonrakerError captured_error;
};

} // namespace

TEST_CASE_METHOD(ExcludeObjectFixture, "exclude_object refuses unsafe names and sends nothing",
                 "[security][injection][print][exclude_utf8]") {
    using std::string_literals::operator""s;
    const std::string names[] = {
        // Line and command separators, control and shell characters.
        "Part_1\nG28\n", "Part\n1", "Part_1\rG28", "Part_1 ; G28 ;", "Part;1", "Part_1\0G28"s,
        "Part_1\x01\x02", "Part&1", "Part|1", "Part`whoami`", "Part$HOME",
        // Whitespace would smuggle extra G-code parameters.
        "Part 1", "Part\t1", "   ", "",
        // Malformed UTF-8 cannot be serialized into the JSON-RPC request.
        "Part\x80",             // lone continuation byte
        "Part\xE6\xB5",         // truncated sequence
        "Part\xE6;G28",         // lead byte followed by ASCII
        "Part\xE0\x82\xA9",     // overlong encoding
        "Part\xED\xA0\x80",     // UTF-16 surrogate half
        "Part\xF4\x90\x80\x80", // above U+10FFFF
        "Part\xC2\x85G28",      // C1 control, U+0085 NEXT LINE
        "Part\xE2\x80\xA8G28",  // U+2028 LINE SEPARATOR
        // Unicode whitespace Klipper strips or splits on.
        "Part\xC2\xA0",             // U+00A0
        "Part\xE1\x9A\x80x",        // U+1680
        "Part\xE1\xA0\x8Ex",        // U+180E
        "Part\xE2\x80\x80x",        // U+2000
        "Part\xE2\x80\x8Ax",        // U+200A
        "Part\xE2\x80\xA9x",        // U+2029
        "Part\xE2\x80\xAFx",        // U+202F
        "Part\xE2\x81\x9Fx",        // U+205F
        "\xE6\xB5\x8B\xE3\x80\x80", // ends in U+3000 IDEOGRAPHIC SPACE
    };
    for (const std::string& name : names) {
        CAPTURE(name);
        exclude(name);
        REQUIRE(error_called);
        CHECK_FALSE(success_called);
        CHECK(captured_error.type == MoonrakerErrorType::VALIDATION_ERROR);
        CHECK(captured_error.method == "exclude_object");
        CHECK(captured_error.message.find("unsafe characters") != std::string::npos);
        CHECK(mock_client.gcode_script_history().empty());
    }
    REQUIRE_NOTHROW(api->exclude_object("Part\n1", nullptr, nullptr));
}
