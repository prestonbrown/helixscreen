// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_calibration_routines.cpp
 * @brief Firmware calibration routines: which printers offer which, what each
 *        sends, and ScriptedStep running them (prompts, waits, power cycles,
 *        aborts, resume).
 */

#include "ui_calibration_routine_overlay.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/printer_capture.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "calibration_routines.h"
#include "config.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "probe_touch_z.h"
#include "scripted_step.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
using namespace helix::calibration;

namespace {

PrinterDiscovery from_capture(const char* slug, bool kalico) {
    const json capture = helix::test::load_printer_capture(slug);
    PrinterDiscovery hw;
    hw.parse_objects(capture.at("printer_objects"));
    hw.set_is_kalico(kalico);
    return hw;
}

/// The Kalico port's K2 Plus in mixed probe mode, from its real config.
PrinterDiscovery kalico_k2() {
    return from_capture("creality_k2_plus_jacobean", true);
}

PrinterDiscovery printer_with(json objects, bool kalico) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.set_is_kalico(kalico);
    return hw;
}

std::vector<std::string> variant_labels(const Routine& r) {
    std::vector<std::string> out;
    for (const auto& v : r.variants) {
        out.emplace_back(v.label);
    }
    return out;
}

} // namespace

TEST_CASE("routines: each printer is offered what its hardware and firmware can run",
          "[calibration_routines][2261]") {
    using Ids = std::vector<std::string>;
    const char* motor = "motor_calibration";
    const char* extruder = "extruder_calibration";
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        Ids routines;
        Ids motor_axes; // checked where named
    };
    const Row rows[] = {
        // Two Z steppers: all four of the guide's motor axes.
        {"Kalico K2 Plus, mixed probe mode",
         kalico_k2(),
         {motor, extruder, "belt_tension", "cutter", "probe_scan_calibration"},
         {"X motor", "Y motor", "Z motor", "Z1 motor"}},
        {"Cartographer mode has no PRTouch probe scan",
         from_capture("creality_k2_plus_jacobean_cartographer", true),
         {motor, extruder, "belt_tension", "cutter"},
         {}},
        // Stock K2 firmware publishes the same objects, but its commands are unconfirmed.
        {"stock K2", from_capture("creality_k2_plus_jacobean", false), {}, {}},
        {"Kalico elsewhere",
         printer_with({"box", "gcode_macro BELT_TENSION", "stepper_x"}, true),
         {},
         {}},
        {"tensioners with no macro, no box",
         printer_with({"belt_mdl x", "belt_mdl y", "motor_control"}, true),
         {motor, extruder},
         {}},
        {"K2 Pro, one Z stepper",
         printer_with({"motor_control", "box", "stepper_z"}, true),
         {motor, extruder, "cutter"},
         {"X motor", "Y motor"}},
        {"PRTouch alone", printer_with({"motor_control", "prtouch"}, true), {motor, extruder}, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(available_routine_ids(row.hw) == row.routines);
        if (!row.motor_axes.empty()) {
            const auto found = find_routine(row.hw, motor);
            REQUIRE(found);
            CHECK(variant_labels(*found) == row.motor_axes);
        }
    }

    // The cutter is offered as a stock macro or the port's two objects; a stock K2
    // publishes both objects without the command.
    CHECK(k2_cutter_calibration_available(printer_with({"gcode_macro CALIBRATE_CUT_POS"}, false)));
    CHECK(k2_cutter_calibration_available(printer_with({"motor_control", "box"}, true)));
    CHECK_FALSE(k2_cutter_calibration_available(printer_with({"motor_control", "box"}, false)));
    CHECK_FALSE(k2_cutter_calibration_available(printer_with({"motor_control"}, true)));
    CHECK_FALSE(k2_cutter_calibration_available(printer_with({"box"}, true)));
}

TEST_CASE("routines: the Kalico K2's nozzle touch sets Z in mixed mode, not Cartographer mode",
          "[calibration_routines][zoffset_touch]") {
    // Mixed: PRTouch homes Z on the nozzle before every print, the Cartographer scans.
    CHECK(helix::sensors::touch_z::firmware_touch_sets_z(kalico_k2()));
    // Cartographer mode: the Cartographer does both, so its own touch setup decides.
    CHECK_FALSE(helix::sensors::touch_z::firmware_touch_sets_z(
        from_capture("creality_k2_plus_jacobean_cartographer", true)));
}

namespace {

/// A RoutineHost that holds what it was handed for the test to answer.
class FakeHost : public RoutineHost {
  public:
    void prompt(const RoutineAction& action, std::function<void()> answered) override {
        prompted = action;
        answer = std::move(answered);
    }
    void keep_resume_point(std::optional<ResumePoint> point) override {
        kept = std::move(point);
        ++keeps;
    }
    void when_printer_back(std::function<void()> b) override {
        back = std::move(b);
    }
    uint64_t connection_session() const override {
        return session;
    }
    void when_reconnected(uint64_t session_at_send, std::function<void()> b) override {
        reconnect_after = session_at_send;
        reconnected = std::move(b);
    }
    bool job_holds_machine() const override {
        return print_holds;
    }
    void cancel() override {
        answer = nullptr;
        back = nullptr;
        reconnected = nullptr;
        ++cancels;
    }

    std::optional<RoutineAction> prompted;
    std::function<void()> answer;
    std::optional<ResumePoint> kept;
    int keeps = 0;
    std::function<void()> back;
    std::function<void()> reconnected;
    uint64_t session = 1;
    uint64_t reconnect_after = 0;
    bool print_holds = false;
    int cancels = 0;
};

/// Forwards each command to the mock, or, while `hold` is set, keeps it for the
/// test to answer.
class HeldAPI : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;
    struct Held {
        std::string gcode;
        SuccessCallback ok;
        ErrorCallback err;
        uint32_t timeout_ms;
    };
    void execute_gcode(const std::string& gcode, SuccessCallback on_success, ErrorCallback on_error,
                       uint32_t timeout_ms = 0, bool silent = false,
                       SuccessCallback on_queued = nullptr, bool caller_surfaces_errors = true,
                       bool bypass_busy_gate = false) override {
        if (!hold) {
            MoonrakerAPIMock::execute_gcode(gcode, std::move(on_success), std::move(on_error),
                                            timeout_ms, silent, std::move(on_queued),
                                            caller_surfaces_errors, bypass_busy_gate);
            return;
        }
        held.push_back({gcode, std::move(on_success), std::move(on_error), timeout_ms});
    }
    void register_method_callback(const std::string& method, const std::string& name,
                                  helix::SharedCallback<void(const json&)> callback) override {
        listeners.insert(name);
        MoonrakerAPIMock::register_method_callback(method, name, std::move(callback));
    }
    bool unregister_method_callback(const std::string& method, const std::string& name) override {
        listeners.erase(name);
        return MoonrakerAPIMock::unregister_method_callback(method, name);
    }
    void emergency_stop(SuccessCallback, ErrorCallback) override {
        ++emergency_stops;
    }
    void restart_klipper(SuccessCallback, ErrorCallback) override {
        ++klipper_restarts;
    }
    std::vector<std::string> held_gcodes() const {
        std::vector<std::string> out;
        for (const auto& h : held) {
            out.push_back(h.gcode);
        }
        return out;
    }
    bool hold = false;
    std::vector<Held> held;
    std::set<std::string> listeners;
    int emergency_stops = 0;
    int klipper_restarts = 0;
};

class RoutineFixture : public LVGLTestFixture {
  public:
    // Speedup 1000: the mock's 3 s firmware restart takes a few ms.
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24, 1000.0};
    helix::PrinterState state;
    HeldAPI api{client, state};
    FakeHost host;
    std::unique_ptr<ScriptedStep> step;
    std::vector<StepProgress> progress;
    std::optional<StepOutcome> outcome;
    std::unique_ptr<StepContext> ctx;

    RoutineFixture() {
        state.init_subjects(false);
        get_printer_state().init_subjects(false);
        client.clear_gcode_script_history();
        ctx = std::make_unique<StepContext>(
            StepContext{api, [this](const StepProgress& p) { progress.push_back(p); },
                        [this](StepOutcome o) { outcome = std::move(o); }, [] {}, 0, 1});
    }
    ~RoutineFixture() override {
        step.reset();
    }

    void run(const Routine& routine, size_t variant, size_t start_at = 0) {
        StepInfo info;
        info.kind = StepKind::Firmware;
        info.id = "test";
        if (const auto* about = routine_info(routine.id)) {
            info.power_cycle = about->power_cycle;
        }
        step = std::make_unique<ScriptedStep>(info, routine, variant, host, start_at);
        step->start(*ctx);
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    std::vector<std::string> sent() const {
        return client.gcode_script_history();
    }
};

Routine routine_of(const char* id) {
    auto r = find_routine(kalico_k2(), id);
    REQUIRE(r);
    return *r;
}

} // namespace

TEST_CASE_METHOD(RoutineFixture, "scripted: the belt and cutter rows send their commands",
                 "[calibration_routines]") {
    struct Row {
        const char* routine;
        size_t variant;
        const char* command;
        uint32_t minutes;
    };
    const Row row = GENERATE(Row{"belt_tension", 0, "BELT_TENSION", 15},
                             Row{"belt_tension", 1, "BELT_TENSION AXES=X", 15},
                             Row{"belt_tension", 2, "BELT_TENSION AXES=Y", 15},
                             Row{"cutter", 0, "CALIBRATE_CUT_POS", 5});
    CAPTURE(row.command);
    const Routine routine = routine_of(row.routine);
    const auto& actions = routine.variants.at(row.variant).actions;
    REQUIRE(actions.size() >= 1);
    CHECK(actions[0].timeout_ms == row.minutes * 60u * 1000u);
    run(routine, row.variant);
    settle();
    CHECK(sent() == std::vector<std::string>{row.command});
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
}

TEST_CASE_METHOD(RoutineFixture, "scripted: motor calibration waits for the owner's hands",
                 "[calibration_routines]") {
    run(routine_of("motor_calibration"), 1);
    settle();
    // Motors off, then the hand move before anything calibrates.
    CHECK(sent() == std::vector<std::string>{"M84"});
    REQUIRE(host.prompted);
    CHECK(host.prompted->art == RoutineArt::Hands);
    CHECK_FALSE(outcome);

    host.answer();
    settle();
    // The mock answers as the port does: position first, then the same command calibrates.
    CHECK(sent() ==
          std::vector<std::string>{"M84", "MOTOR_CALIBRATE AXIS=Y", "MOTOR_CALIBRATE AXIS=Y"});
    CHECK(host.keeps == 0);
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
    CHECK(outcome->result.summary == "Y motor");
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: an answer that comes after the step is gone moves nothing",
                 "[calibration_routines]") {
    run(routine_of("motor_calibration"), 0);
    settle();
    REQUIRE(host.answer);
    // The screen still holds the button's callback when the step goes away.
    auto late = host.answer;
    step.reset();
    late();
    settle();
    CHECK(sent() == std::vector<std::string>{"M84"});
    CHECK_FALSE(outcome);
}

TEST_CASE_METHOD(RoutineFixture, "scripted: abort at a prompt stops without a firmware restart",
                 "[calibration_routines]") {
    run(routine_of("motor_calibration"), 0);
    settle();
    REQUIRE(host.answer);
    CHECK_FALSE(step->abort_restarts_firmware());

    step->abort();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Aborted);
    CHECK(host.cancels == 1);
    CHECK(client.get_klippy_state() == MoonrakerClientMock::KlippyState::READY);
    // The prompt is gone: nothing more is sent.
    settle();
    CHECK(sent() == std::vector<std::string>{"M84"});
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: abort while Klipper runs a command sends M112 and a firmware restart",
                 "[calibration_routines]") {
    run(routine_of("cutter"), 0);
    // Klipper's answer is still queued: the command counts as running.
    REQUIRE(step->abort_restarts_firmware());
    step->abort();
    CHECK(api.emergency_stops == 1);
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Aborted);
    // The late answer to the aborted command moves nothing on.
    outcome.reset();
    settle();
    CHECK_FALSE(outcome);
    for (int i = 0; i < 200 && client.get_klippy_state() != MoonrakerClientMock::KlippyState::READY;
         ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: a power cycle keeps the resume point until the routine ends",
                 "[calibration_routines]") {
    run(routine_of("extruder_calibration"), 0);
    settle();
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=encoder"});
    // Kept before the owner is asked to cut the power: the offset stage is next.
    REQUIRE(host.kept);
    CHECK(host.kept->routine == "extruder_calibration");
    CHECK(host.kept->action == 2);
    // When it was asked, so a later session can check the printer restarted since.
    CHECK(host.kept->requested_at > 0);
    REQUIRE(host.back);
    CHECK_FALSE(outcome);

    host.back();
    settle();
    // Back: the owner says when to go on.
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=encoder"});
    REQUIRE(host.prompted);
    CHECK(std::string(host.prompted->back_prompt).find("offset") != std::string::npos);
    host.answer();
    settle();
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=encoder",
                                             "MOTOR_CALIBRATE AXIS=E STAGE=offset"});
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
    CHECK_FALSE(host.kept);
}

TEST_CASE_METHOD(RoutineFixture, "scripted: aborting during the power cycle drops the resume point",
                 "[calibration_routines]") {
    run(routine_of("extruder_calibration"), 0);
    settle();
    REQUIRE(host.kept);
    step->abort();
    CHECK_FALSE(host.kept);
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Aborted);
}

TEST_CASE("power cycle latch: back takes a dropped connection and a fresh ready",
          "[calibration_routines]") {
    PowerCycleLatch latch;
    latch.reset(7);
    // Still connected with Klipper ready: nothing happened.
    CHECK_FALSE(latch.update(true, true, 7));
    // A Klipper restart alone keeps the connection.
    CHECK_FALSE(latch.update(true, false, 7));
    CHECK_FALSE(latch.update(true, true, 7));
    // The connection drops and comes back; the cached READY of the old session is no answer.
    CHECK_FALSE(latch.update(false, false, 8));
    CHECK_FALSE(latch.update(true, false, 8));
    CHECK_FALSE(latch.update(true, true, 7));
    // Klipper reports ready live in the new session.
    CHECK(latch.update(true, true, 8));

    // Then the uptime: shorter than the time since the request proves a reboot.
    CHECK(rebooted_since_request(40.0, 95.0));
    // A WiFi drop or a Moonraker restart leaves the host's uptime long.
    CHECK_FALSE(rebooted_since_request(86400.0, 95.0));
    // An unreadable uptime proves nothing.
    CHECK_FALSE(rebooted_since_request(-1.0, 95.0));
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: an overdue command is finished only when Klipper answers behind it",
                 "[calibration_routines]") {
    api.hold = true;
    run(routine_of("cutter"), 0);
    REQUIRE(api.held.size() == 1);
    CHECK(api.held[0].gcode == "CALIBRATE_CUT_POS");
    // The answer never comes in time.
    api.held[0].err(MoonrakerError::timeout("printer.gcode.script", api.held[0].timeout_ms));
    settle();
    REQUIRE(api.held.size() == 2);
    CHECK(api.held[1].gcode == "M400");
    CHECK(step->overdue());
    // Still running: Stop still means M112.
    CHECK(step->abort_restarts_firmware());
    CHECK_FALSE(outcome);
    // Still busy after the next question too.
    api.held[1].err(MoonrakerError::timeout("printer.gcode.script", api.held[1].timeout_ms));
    settle();
    REQUIRE(api.held.size() == 3);
    CHECK(api.held[2].gcode == "M400");
    CHECK_FALSE(outcome);
    // Klipper answers the M400: the cutter search before it has finished.
    api.held[2].ok();
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
    CHECK_FALSE(step->overdue());
}

namespace {

// motor_control.py#cmd_MOTOR_CALIBRATE's console lines, as respond_info sends them.
constexpr const char* kMotorWaits =
    "// Calibration should be run with the printhead in the middle and the bed at the bottom. "
    "Run this command again after positioning the printer.";
constexpr const char* kMotorCalibrating = "// X: calibrating...";
constexpr const char* kMotorCompleted = "// MOTOR_CALIBRATE: completed axes=X";

void console(MoonrakerClientMock& client, const std::string& line) {
    client.dispatch_method_callback(
        "notify_gcode_response",
        json{{"method", "notify_gcode_response"}, {"params", json::array({line})}});
}

} // namespace

TEST_CASE("routines: the motor's positioning reply is told from its calibrating one",
          "[calibration_routines]") {
    const RoutineAction action = routine_of("motor_calibration").variants.at(0).actions.at(2);
    REQUIRE(action.op == RoutineOp::PositionedGcode);
    CHECK(firmware_reply_begins(kMotorWaits, action.waits_reply));
    // Without Klipper's prefix too.
    CHECK(firmware_reply_begins(std::string(kMotorWaits).substr(3), action.waits_reply));
    CHECK_FALSE(firmware_reply_begins(kMotorCalibrating, action.waits_reply));
    CHECK_FALSE(firmware_reply_begins(kMotorCompleted, action.waits_reply));
    CHECK(firmware_reply_is(kMotorCompleted, action.done_reply));
    CHECK_FALSE(firmware_reply_is(kMotorCalibrating, action.done_reply));
    // Another axis's completion is not this one's: Z1's line never finishes Z.
    const RoutineAction z = routine_of("motor_calibration").variants.at(2).actions.at(2);
    REQUIRE(std::string(z.text) == "MOTOR_CALIBRATE AXIS=Z");
    CHECK(firmware_reply_is("// MOTOR_CALIBRATE: completed axes=Z", z.done_reply));
    CHECK_FALSE(firmware_reply_is("// MOTOR_CALIBRATE: completed axes=Z1", z.done_reply));
    CHECK_FALSE(firmware_reply_is(kMotorCompleted, z.done_reply));
    CHECK_FALSE(firmware_reply_begins(kMotorWaits, ""));
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: a firmware already waiting calibrates where the owner put the head",
                 "[calibration_routines]") {
    api.hold = true;
    run(routine_of("motor_calibration"), 0);
    REQUIRE(api.held.size() == 1);
    api.held[0].ok(); // M84
    settle();
    REQUIRE(host.answer);
    host.answer();
    settle();
    REQUIRE(api.held.size() == 2);
    // Armed by an earlier run (the console, or before this app restarted): it calibrates now.
    console(client, kMotorCalibrating);
    console(client, kMotorCompleted);
    api.held[1].ok();
    settle();
    CHECK(api.held_gcodes() == std::vector<std::string>{"M84", "MOTOR_CALIBRATE AXIS=X"});
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
    CHECK_FALSE(step->firmware_armed());
}

namespace {

/// Runs the motor routine to its MOTOR_CALIBRATE, which is left held.
void to_motor_command(RoutineFixture& f) {
    f.api.hold = true;
    f.run(routine_of("motor_calibration"), 0);
    REQUIRE(f.api.held.size() == 1);
    f.api.held[0].ok(); // M84
    f.settle();
    REQUIRE(f.host.answer);
    f.host.answer();
    f.settle();
    REQUIRE(f.api.held.size() == 2);
}

} // namespace

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: when the firmware asks for positioning the command goes once more",
                 "[calibration_routines]") {
    to_motor_command(*this);
    console(client, kMotorWaits);
    api.held[1].ok();
    settle();
    // The head is already positioned: no second prompt.
    REQUIRE(api.held.size() == 3);
    CHECK(api.held[2].gcode == "MOTOR_CALIBRATE AXIS=X");
    CHECK(step->firmware_armed());
    console(client, kMotorCalibrating);
    console(client, kMotorCompleted);
    api.held[2].ok();
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
    CHECK_FALSE(step->firmware_armed());
    CHECK(api.listeners.empty());
}

TEST_CASE_METHOD(RoutineFixture, "scripted: a motor run with no completion line fails",
                 "[calibration_routines]") {
    // The cause is the error line when there is one.
    const bool error = GENERATE(true, false);
    CAPTURE(error);
    to_motor_command(*this);
    const std::string line = error ? "!! X offset calibration failed" : "// Klipper state: Ready";
    console(client, line);
    api.held[1].ok();
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Failed);
    CHECK((outcome->cause == line) == error);
    CHECK(api.held.size() == 2);
    // The listener goes with the step's end.
    CHECK(api.listeners.empty());
}

TEST_CASE_METHOD(RoutineFixture, "scripted: an overdue command fails on an error",
                 "[calibration_routines]") {
    // An error line, even when M400 then answers, or a rejected M400.
    const bool error_line = GENERATE(true, false);
    CAPTURE(error_line);
    api.hold = true;
    run(routine_of("cutter"), 0);
    api.held[0].err(MoonrakerError::timeout("printer.gcode.script", api.held[0].timeout_ms));
    settle();
    REQUIRE(api.held.size() == 2);
    if (error_line) {
        console(client, "!! CALIBRATE_CUT_POS failed: no cutter hit");
        api.held[1].ok(); // M400
    } else {
        MoonrakerError rejected;
        rejected.type = MoonrakerErrorType::JSON_RPC_ERROR;
        rejected.message = "Klippy Disconnected";
        api.held[1].err(rejected);
    }
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Failed);
    CHECK(api.listeners.empty());
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: a connection lost mid-command asks again once it is back, keeping the "
                 "resume point",
                 "[calibration_routines]") {
    host.kept = ResumePoint{"extruder_calibration", 0, 2};
    api.hold = true;
    run(routine_of("extruder_calibration"), 0, 2);
    REQUIRE(api.held.size() == 1);
    MoonrakerError lost;
    lost.type = MoonrakerErrorType::CONNECTION_LOST;
    api.held[0].err(lost);
    settle();
    // Nothing is asked until the connection is back, and nothing is given up.
    CHECK(host.reconnect_after == 1);
    CHECK(api.held.size() == 1);
    CHECK_FALSE(outcome);
    REQUIRE(host.kept);
    REQUIRE(host.reconnected);
    host.reconnected();
    settle();
    REQUIRE(api.held.size() == 2);
    CHECK(api.held[1].gcode == "M400");
    api.held[1].ok();
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
}

TEST_CASE("history: a malformed resume point is dropped, not half-read", "[calibration_routines]") {
    const json doc = history_to_json(History{}, ResumePoint{"extruder_calibration", 0, 2});
    REQUIRE(resume_from_json(doc));
    json bad = doc;
    bad["resume"]["action"] = -1;
    CHECK_FALSE(resume_from_json(bad));
    bad = doc;
    bad["resume"].erase("routine");
    CHECK_FALSE(resume_from_json(bad));
}

// The routine screen

namespace {

/// Serves one stored history document and keeps what is written back.
class HistoryDbAPI : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;
    void database_get_item(const std::string&, const std::string&,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback) override {
        on_success(stored);
    }
    void database_post_item(const std::string&, const std::string&, const json& value,
                            helix::SharedCallback<void()> on_success, ErrorCallback) override {
        stored = value;
        if (on_success) {
            on_success();
        }
    }
    json stored;
};

/// Puts the app globals a routine screen case changes back, however the case
/// ends: the global API, the printer's hardware and the calibration history.
struct ScreenGlobalsGuard {
    helix::IMoonrakerAPI* previous_api = get_moonraker_api();
    ~ScreenGlobalsGuard() {
        CalibrationHistory::instance().clear();
        get_printer_state().set_hardware(PrinterDiscovery{});
        set_moonraker_api(previous_api);
    }
};

/// Holds first-run setup as done (or not) for one case, both the root and
/// the active printer's flag Config::is_wizard_required() reads.
struct SetupDoneGuard {
    explicit SetupDoneGuard(bool done) {
        Config* c = Config::get_instance();
        REQUIRE(c != nullptr);
        root_ = c->get<bool>("/wizard_completed", false);
        printer_ = c->get<bool>(c->df() + "wizard_completed", false);
        c->set<bool>("/wizard_completed", done);
        c->set<bool>(c->df() + "wizard_completed", done);
    }
    ~SetupDoneGuard() {
        Config* c = Config::get_instance();
        c->set<bool>("/wizard_completed", root_);
        c->set<bool>(c->df() + "wizard_completed", printer_);
    }
    bool root_ = false;
    bool printer_ = false;
};

/// The app a routine screen runs in: panels, the Kalico K2 and an @p Api as the global one.
template <class Api> class RoutineScreen : public LVGLUITestFixture {
  public:
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<Api> api_ptr;
    ScreenGlobalsGuard globals;

    RoutineScreen() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        state.init_subjects(false);
        api_ptr = std::make_unique<Api>(client, state);
        set_moonraker_api(api_ptr.get());
        get_printer_state().init_subjects(false);
        get_printer_state().set_hardware(kalico_k2());
        helix::ui::init_calibration_routine_handlers();
        client.clear_gcode_script_history();
    }

    Api& api() {
        return *api_ptr;
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    /// Gives the history store what a power cycle left, as the app reads it on start.
    void load_history(const ResumePoint& point) {
        api().stored = history_to_json(History{}, point);
        CalibrationHistory::instance().clear();
        CalibrationHistory::instance().load(api());
        drain();
    }
    void finish() {
        drain();
        process_lvgl(50);
    }
};

/// Delivers what a live, ready Klipper reports over a connected client.
void connected_and_ready(double eventtime) {
    auto& net = get_printer_state().network_state();
    net.apply_webhooks(json{{"state", "ready"}}, eventtime, false, net.klippy_epoch());
    net.mark_klippy_state_live();
    lv_subject_set_int(net.get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
}

void disconnected() {
    auto& net = get_printer_state().network_state();
    net.reset_klippy_state_freshness();
    lv_subject_set_int(net.get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
}

} // namespace

TEST_CASE_METHOD(RoutineScreen<MoonrakerAPIMock>,
                 "routine screen: a belt tile runs the picked belt and records the result",
                 "[calibration_routines][calibration_hub]") {
    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("belt_tension"));
    drain();
    REQUIRE(overlay.get_root() != nullptr);
    // One chip per belt choice.
    CHECK(lv_obj_find_by_name(overlay.get_root(), "cal_routine_variant_2") != nullptr);
    overlay.choose_variant(1);
    overlay.start();
    drain();
    CHECK(client.gcode_script_history() == std::vector<std::string>{"BELT_TENSION AXES=X"});
    CHECK_FALSE(overlay.busy());
    CHECK(CalibrationHistory::instance().entry("belt_tension") != nullptr);

    overlay.primary(); // Done
    finish();
}

TEST_CASE_METHOD(RoutineScreen<HistoryDbAPI>,
                 "routine screen: after a restart the routine goes on from its resume point",
                 "[calibration_routines][calibration_hub]") {
    // With setup done nothing stops the page opening by itself; during setup it stays
    // shut and the routine's tile leads to it.
    const bool setup_done = GENERATE(true, false);
    CAPTURE(setup_done);
    SetupDoneGuard setup(setup_done);
    auto& history = CalibrationHistory::instance();
    // Asked an hour ago, and the mock host has been up only since this case began.
    const auto asked = static_cast<int64_t>(std::time(nullptr)) - 3600;
    load_history(ResumePoint{"extruder_calibration", 0, 2, setup_done ? asked : 0});

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    CHECK(overlay.resume_shown() == setup_done);
    if (!setup_done) {
        REQUIRE(overlay.open("extruder_calibration"));
        drain();
        CHECK(overlay.resume_shown());
        overlay.back(); // gives the routine up
        finish();
        CHECK_FALSE(history.resume());
        return;
    }
    REQUIRE(overlay.get_root() != nullptr);
    // Nothing moves until the owner taps Continue.
    CHECK(client.gcode_script_history().empty());

    overlay.primary(); // Continue
    drain();
    CHECK(client.gcode_script_history() ==
          std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=offset"});
    CHECK_FALSE(history.resume());
    CHECK_FALSE(resume_from_json(api().stored));

    overlay.primary(); // Done
    finish();
}

TEST_CASE_METHOD(RoutineScreen<HistoryDbAPI>,
                 "routine screen: after an app restart with no reboot the routine does not go on",
                 "[calibration_routines][calibration_hub]") {
    SetupDoneGuard setup(true);
    // The app crashed or updated a minute after asking; the printer never went off.
    client.simulate_host_booted(3600.0);
    load_history(
        ResumePoint{"extruder_calibration", 0, 2, static_cast<int64_t>(std::time(nullptr)) - 60});

    // Its tile opens the resume page (the page may already have opened by itself).
    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("extruder_calibration"));
    drain();
    REQUIRE(overlay.resume_shown());
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "cal_routine_detail"))) ==
          "The printer has not restarted yet.");
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "cal_routine_primary_hidden")) == 1);
    overlay.primary(); // Continue, were it shown
    drain();
    CHECK(client.gcode_script_history().empty());
    overlay.back();
    finish();
}

TEST_CASE("routine screen: a waiting routine opens by itself only over nothing that matters",
          "[calibration_routines]") {
    using helix::ui::resume_opens_itself;
    using helix::ui::ResumeGate;
    CHECK(resume_opens_itself(ResumeGate{}));
    ResumeGate printing;
    printing.job_holds_machine = true;
    CHECK_FALSE(resume_opens_itself(printing));
    ResumeGate dialog;
    dialog.modal_up = true;
    CHECK_FALSE(resume_opens_itself(dialog));
    ResumeGate setup;
    setup.setup_running = true;
    CHECK_FALSE(resume_opens_itself(setup));
    ResumeGate again;
    again.opened_this_session = true;
    CHECK_FALSE(resume_opens_itself(again));
}

TEST_CASE_METHOD(RoutineScreen<HeldAPI>,
                 "routine screen: a motor run that fails with the firmware waiting offers a "
                 "Klipper restart, never M112",
                 "[calibration_routines][calibration_hub]") {
    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("motor_calibration"));
    drain();
    api().hold = true;
    overlay.start();
    REQUIRE(api().held.size() == 1);
    api().held[0].ok(); // M84
    drain();
    overlay.primary(); // Calibrate, at the hand move
    drain();
    REQUIRE(api().held.size() == 2);
    console(client, kMotorWaits);
    api().held[1].ok();
    drain();
    REQUIRE(api().held.size() == 3);
    // The firmware now waits, and the run that should calibrate fails.
    console(client, "!! X offset calibration failed");
    api().held[2].ok();
    drain();
    CHECK_FALSE(overlay.busy());

    overlay.primary(); // Restart Klipper
    finish();
    CHECK(api().klipper_restarts == 1);
    CHECK(api().emergency_stops == 0);
    const auto sent = api().held_gcodes();
    CHECK(std::find(sent.begin(), sent.end(), "M112") == sent.end());
}

TEST_CASE_METHOD(RoutineScreen<MoonrakerAPIMock>,
                 "routine screen: a mock power cycle brings the extruder routine to its offset "
                 "stage",
                 "[calibration_routines][calibration_hub]") {
    client.connect("ws://mock/websocket", []() {}, []() {});
    // The API sends to a connected client only with its own state's Klipper ready.
    state.set_klippy_state_sync(helix::KlippyState::READY);
    connected_and_ready(1.0);

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("extruder_calibration"));
    drain();
    overlay.start();
    drain();
    REQUIRE(overlay.awaiting_power_cycle());

    // The mock's stand-in for the power going off and on: its link drops,
    // which restarts its host's uptime, and comes back with Klipper ready.
    // The real client starts a new connection session when the socket closes.
    client.disconnect();
    disconnected();
    drain();
    client.connect("ws://mock/websocket", []() {}, []() {});
    state.set_klippy_state_sync(helix::KlippyState::READY);
    SECTION("the host rebooted: on to the offset stage") {
        connected_and_ready(2.0);
        drain();

        CHECK_FALSE(overlay.awaiting_power_cycle());
        CHECK(
            std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "cal_routine_phase"))) ==
            "The printer is back. Continue with the offset stage.");
        // Nothing goes out until the owner taps Continue.
        CHECK(client.gcode_script_history() ==
              std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=encoder"});
        overlay.primary(); // Continue
        drain();
        CHECK(client.gcode_script_history() ==
              std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=encoder",
                                       "MOTOR_CALIBRATE AXIS=E STAGE=offset"});
        overlay.primary(); // Done
    }
    SECTION("the link drops again while the uptime is asked: the next reconnect still counts") {
        client.defer_next("machine.proc_stats");
        connected_and_ready(2.0);
        drain();
        REQUIRE(client.call_count("machine.proc_stats") >= 1);
        client.disconnect();
        disconnected();
        MoonrakerError lost;
        lost.type = MoonrakerErrorType::CONNECTION_LOST;
        client.fire_deferred_error("machine.proc_stats", lost);
        drain();
        CHECK(overlay.awaiting_power_cycle());
        client.connect("ws://mock/websocket", []() {}, []() {});
        connected_and_ready(3.0);
        drain();
        CHECK_FALSE(overlay.awaiting_power_cycle());
        CHECK(
            std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "cal_routine_phase"))) ==
            "The printer is back. Continue with the offset stage.");
        overlay.stop();
    }
    SECTION("the link came back without a reboot: still waiting") {
        // A WiFi drop or a Moonraker restart: the host's uptime stays long.
        client.simulate_host_booted(3600.0);
        connected_and_ready(2.0);
        drain();
        CHECK(overlay.awaiting_power_cycle());
        CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(
                  nullptr, "cal_routine_detail"))) == "The printer has not restarted yet.");
        CHECK(client.gcode_script_history() ==
              std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=encoder"});
        overlay.stop();
    }
    finish();
}

TEST_CASE_METHOD(RoutineScreen<HeldAPI>,
                 "routine screen: a command whose answer the connection lost goes on after the "
                 "reconnect",
                 "[calibration_routines][calibration_hub]") {
    connected_and_ready(1.0);

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("cutter"));
    drain();
    api().hold = true;
    overlay.start();
    REQUIRE(api().held.size() == 1);
    // The drop as the real client delivers it: the new session first, then
    // every pending request fails with CONNECTION_LOST.
    disconnected();
    MoonrakerError lost;
    lost.type = MoonrakerErrorType::CONNECTION_LOST;
    api().held[0].err(lost);
    drain();
    CHECK(api().held.size() == 1);
    REQUIRE(overlay.busy());
    connected_and_ready(2.0);
    drain();
    REQUIRE(api().held.size() == 2);
    CHECK(api().held[1].gcode == "M400");
    api().held[1].ok();
    drain();
    CHECK_FALSE(overlay.busy());
    CHECK(api().emergency_stops == 0);
    overlay.primary(); // Done
    finish();
}

TEST_CASE_METHOD(RoutineScreen<MoonrakerAPIMock>,
                 "routine screen: a print started at the hand move holds the motor command",
                 "[calibration_routines][calibration_hub]") {
    lv_subject_t* blocked = get_printer_state().print_state().get_machine_motion_blocked_subject();

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("motor_calibration"));
    drain();
    overlay.start();
    drain();
    REQUIRE(client.gcode_script_history() == std::vector<std::string>{"M84"});
    // Mainsail starts a print while the owner positions the head.
    lv_subject_set_int(blocked, 1);
    overlay.primary(); // Calibrate
    drain();
    CHECK(client.gcode_script_history() == std::vector<std::string>{"M84"});
    CHECK(overlay.busy());
    lv_subject_set_int(blocked, 0);
    overlay.primary();
    drain();
    CHECK(client.gcode_script_history().size() == 3);
    overlay.primary(); // Done
    finish();
}

// The cutter search's progress, from the console lines of a real K2 run.

namespace {

const ProgressSource& cutter_progress() {
    const auto r = routine_of("cutter");
    REQUIRE(r.variants[0].actions[0].progress);
    return *r.variants[0].actions[0].progress;
}

} // namespace

TEST_CASE("routines: the cutter's range is read from the box config, else the fallbacks",
          "[calibration_routines][cutter_progress]") {
    const auto& src = cutter_progress();
    struct Row {
        json config;
        double start, end;
    };
    const Row rows[] = {
        // Text as configfile.config holds values, numbers as configfile.settings does.
        {{{"box", {{"pre_cut_cal_pos_x", "-4.0"}, {"check_cut_pos_x_min", "-8.0"}}}}, -4.0, -8.0},
        {{{"box", {{"pre_cut_cal_pos_x", -4.0}, {"check_cut_pos_x_min", -8.0}}}}, -4.0, -8.0},
        {json::object(), -5.0, -9.5},
        {{{"box", {{"pre_cut_cal_pos_x", "-4.0"}}}}, -4.0, -9.5},
    };
    for (const Row& row : rows) {
        CAPTURE(row.config.dump());
        const auto range = progress_range(src, row.config);
        CHECK(range.start == row.start);
        CHECK(range.end == row.end);
    }
}

TEST_CASE_METHOD(RoutineFixture, "scripted: the cutter search's strokes move the progress",
                 "[calibration_routines][cutter_progress]") {
    api.hold = true;
    run(routine_of("cutter"), 0);
    settle();
    REQUIRE(progress.size() == 1);
    CHECK(progress.back().percent == 0);

    console(client, "// Cut calibration: probing X=-7.0000");
    settle();
    REQUIRE(progress.size() == 2);
    CHECK(progress.back().percent == 44);
    CHECK(progress.back().detail == "Cut calibration: probing X=-7.0000");

    // A line that places nothing leaves the bar and the detail where they were.
    console(client, "// Cut calibration: first protection hit at X=-9.0000");
    console(client, "// Klipper state: Ready");
    settle();
    CHECK(progress.size() == 2);

    // A stroke that reads further back never moves the bar backward.
    console(client, "// Cut calibration: probing X=-6.0000");
    settle();
    CHECK(progress.size() == 3);
    CHECK(progress.back().percent == 44);

    console(client, "// Cut calibration: probing X=-9.1000");
    settle();
    CHECK(progress.back().percent == 91);

    console(client, "// Cut calibration complete: first_hit_x=-9.0000 second_hit_x=-9.1000 "
                    "cut_pos_offset=0.4000 saved_cut_pos_x=-8.7000");
    settle();
    CHECK(progress.back().percent == 100);
}
