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
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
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
#include <fstream>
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

// The table: which printer offers which routine

TEST_CASE("routines: the Kalico K2 port in mixed probe mode offers every routine",
          "[calibration_routines]") {
    const PrinterDiscovery hw = kalico_k2();
    CHECK(available_routine_ids(hw) ==
          std::vector<std::string>{"motor_calibration", "extruder_calibration", "belt_tension",
                                   "cutter", "probe_scan_calibration"});
    // Two Z steppers: all four of the guide's motor axes.
    const auto motor = find_routine(hw, "motor_calibration");
    REQUIRE(motor);
    CHECK(variant_labels(*motor) ==
          std::vector<std::string>{"X motor", "Y motor", "Z motor", "Z1 motor"});
}

TEST_CASE("routines: Cartographer mode has no PRTouch probe scan routine",
          "[calibration_routines]") {
    const PrinterDiscovery hw = from_capture("creality_k2_plus_jacobean_cartographer", true);
    const auto ids = available_routine_ids(hw);
    CHECK(std::find(ids.begin(), ids.end(), "probe_scan_calibration") == ids.end());
    CHECK(std::find(ids.begin(), ids.end(), "cutter") != ids.end());
}

TEST_CASE("routines: the Kalico K2's nozzle touch sets Z in mixed mode, not Cartographer mode",
          "[calibration_routines][zoffset_touch]") {
    // Mixed: PRTouch homes Z on the nozzle before every print, the Cartographer scans.
    CHECK(helix::sensors::touch_z::firmware_touch_sets_z(kalico_k2()));
    // Cartographer mode: the Cartographer does both, so its own touch setup decides.
    CHECK_FALSE(helix::sensors::touch_z::firmware_touch_sets_z(
        from_capture("creality_k2_plus_jacobean_cartographer", true)));
}

TEST_CASE("routines: none on a printer no provider row matches", "[calibration_routines]") {
    // Stock K2 firmware publishes the same objects and macros; its commands
    // are not confirmed on hardware, so it has no row yet.
    const PrinterDiscovery stock = from_capture("creality_k2_plus_jacobean", false);
    CHECK(available_routines(stock).empty());
    // Kalico on any other printer.
    CHECK(available_routines(printer_with({"box", "gcode_macro BELT_TENSION", "stepper_x"}, true))
              .empty());
}

TEST_CASE("routines: the K2 cutter is offered as a stock macro or the port's objects",
          "[calibration_routines][2261]") {
    CHECK(k2_cutter_calibration_available(printer_with({"gcode_macro CALIBRATE_CUT_POS"}, false)));
    CHECK(k2_cutter_calibration_available(printer_with({"motor_control", "box"}, true)));
    // A stock K2 publishes both objects without the command.
    CHECK_FALSE(k2_cutter_calibration_available(printer_with({"motor_control", "box"}, false)));
    CHECK_FALSE(k2_cutter_calibration_available(printer_with({"motor_control"}, true)));
    CHECK_FALSE(k2_cutter_calibration_available(printer_with({"box"}, true)));
}

TEST_CASE("routines: each routine needs its own hardware on the Kalico port",
          "[calibration_routines]") {
    // Tensioners without the macro that drives them; no box for the cutter.
    CHECK(
        available_routine_ids(printer_with({"belt_mdl x", "belt_mdl y", "motor_control"}, true)) ==
        std::vector<std::string>{"motor_calibration", "extruder_calibration"});
    // The cutter needs motor_control and box; one Z stepper calibrates X and Y only.
    const PrinterDiscovery k2_pro = printer_with({"motor_control", "box", "stepper_z"}, true);
    CHECK(available_routine_ids(k2_pro) ==
          std::vector<std::string>{"motor_calibration", "extruder_calibration", "cutter"});
    CHECK(variant_labels(*find_routine(k2_pro, "motor_calibration")) ==
          std::vector<std::string>{"X motor", "Y motor"});
    // PRTouch alone (PRTouch probe mode) needs no probe calibration.
    const auto ids = available_routine_ids(printer_with({"motor_control", "prtouch"}, true));
    CHECK(std::find(ids.begin(), ids.end(), "probe_scan_calibration") == ids.end());
}

TEST_CASE("routines: every routine the table offers is one the catalog knows",
          "[calibration_routines]") {
    for (const auto& r : available_routines(kalico_k2())) {
        INFO(r.id);
        REQUIRE(routine_info(r.id) != nullptr);
        CHECK(step_name(r.id) != nullptr);
        CHECK_FALSE(r.variants.empty());
    }
}

// ScriptedStep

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
    SECTION("both belts") {
        run(routine_of("belt_tension"), 0);
        settle();
        CHECK(sent() == std::vector<std::string>{"BELT_TENSION"});
    }
    SECTION("the X belt") {
        run(routine_of("belt_tension"), 1);
        settle();
        CHECK(sent() == std::vector<std::string>{"BELT_TENSION AXES=X"});
    }
    SECTION("the Y belt") {
        run(routine_of("belt_tension"), 2);
        settle();
        CHECK(sent() == std::vector<std::string>{"BELT_TENSION AXES=Y"});
    }
    SECTION("the cutter") {
        run(routine_of("cutter"), 0);
        settle();
        CHECK(sent() == std::vector<std::string>{"CALIBRATE_CUT_POS"});
    }
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
}

TEST_CASE("scripted: belt tensioning and the cutter search keep their long timeouts",
          "[calibration_routines]") {
    for (const auto& v : routine_of("belt_tension").variants) {
        REQUIRE(v.actions.size() == 1);
        CHECK(v.actions[0].timeout_ms == 15u * 60u * 1000u);
    }
    CHECK(routine_of("cutter").variants.at(0).actions.at(0).timeout_ms == 5u * 60u * 1000u);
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

TEST_CASE_METHOD(RoutineFixture, "scripted: a print started at the prompt holds the next command",
                 "[calibration_routines]") {
    run(routine_of("motor_calibration"), 0);
    settle();
    REQUIRE(host.answer);
    host.print_holds = true;
    host.prompted.reset();
    host.answer();
    settle();
    // Still at the prompt: nothing that moves the machine went out.
    CHECK(sent() == std::vector<std::string>{"M84"});
    REQUIRE(host.prompted);
    REQUIRE(host.answer);
    host.print_holds = false;
    host.answer();
    settle();
    CHECK(sent().size() == 3);
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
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

TEST_CASE_METHOD(RoutineFixture, "scripted: a resumed routine goes on from its resume point",
                 "[calibration_routines]") {
    host.kept = ResumePoint{"extruder_calibration", 0, 2};
    run(routine_of("extruder_calibration"), 0, 2);
    settle();
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=offset"});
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

TEST_CASE_METHOD(RoutineFixture, "scripted: an error line fails the motor run",
                 "[calibration_routines]") {
    to_motor_command(*this);
    console(client, "!! X offset calibration failed");
    api.held[1].ok();
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Failed);
    CHECK(outcome->cause == "!! X offset calibration failed");
    // The listener goes with the step's end.
    CHECK(api.listeners.empty());
}

TEST_CASE_METHOD(RoutineFixture, "scripted: an unrelated line is not the motor finishing",
                 "[calibration_routines]") {
    to_motor_command(*this);
    console(client, "// Klipper state: Ready");
    api.held[1].ok();
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Failed);
    CHECK(api.held.size() == 2);
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: an error line while overdue fails even when M400 answers",
                 "[calibration_routines]") {
    api.hold = true;
    run(routine_of("cutter"), 0);
    api.held[0].err(MoonrakerError::timeout("printer.gcode.script", api.held[0].timeout_ms));
    settle();
    REQUIRE(api.held.size() == 2);
    console(client, "!! CALIBRATE_CUT_POS failed: no cutter hit");
    api.held[1].ok(); // M400
    settle();
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Failed);
}

TEST_CASE_METHOD(RoutineFixture, "scripted: a timeout followed by an error fails",
                 "[calibration_routines]") {
    api.hold = true;
    run(routine_of("cutter"), 0);
    api.held[0].err(MoonrakerError::timeout("printer.gcode.script", api.held[0].timeout_ms));
    settle();
    REQUIRE(api.held.size() == 2);
    MoonrakerError rejected;
    rejected.type = MoonrakerErrorType::JSON_RPC_ERROR;
    rejected.message = "Klippy Disconnected";
    api.held[1].err(rejected);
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

TEST_CASE("history: the resume point round-trips with the history", "[calibration_routines]") {
    History h;
    h["cutter"] = HistoryEntry{"2026-12-03", "", json::object()};
    const ResumePoint point{"extruder_calibration", 0, 2};
    const json doc = history_to_json(h, point);
    CHECK(resume_from_json(doc) == point);
    REQUIRE(history_from_json(doc));
    CHECK(history_from_json(doc)->count("cutter") == 1);
    // No point kept: none read back.
    CHECK_FALSE(resume_from_json(history_to_json(h)));
    // A malformed point is dropped, not half-read.
    json bad = doc;
    bad["resume"]["action"] = -1;
    CHECK_FALSE(resume_from_json(bad));
    bad = doc;
    bad["resume"].erase("routine");
    CHECK_FALSE(resume_from_json(bad));
}

// The routine screen

namespace {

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

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: a belt tile runs the picked belt and records the result",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    client.clear_gcode_script_history();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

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
    drain();
    process_lvgl(50);
}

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

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: after a restart the routine goes on from its resume point",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    HistoryDbAPI api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    client.clear_gcode_script_history();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

    // Setup is done, so nothing stops the page opening by itself.
    SetupDoneGuard setup(true);

    // What the history holds after the power cycle restarted the app: asked
    // an hour ago, and the mock host has been up only since this case began.
    api.stored =
        history_to_json(History{}, ResumePoint{"extruder_calibration", 0, 2,
                                               static_cast<int64_t>(std::time(nullptr)) - 3600});
    auto& history = CalibrationHistory::instance();
    history.clear();
    history.load(api);
    drain();

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.resume_shown());
    REQUIRE(overlay.get_root() != nullptr);
    // Nothing moves until the owner taps Continue.
    CHECK(client.gcode_script_history().empty());

    overlay.primary(); // Continue
    drain();
    CHECK(client.gcode_script_history() ==
          std::vector<std::string>{"MOTOR_CALIBRATE AXIS=E STAGE=offset"});
    CHECK_FALSE(history.resume());
    CHECK_FALSE(resume_from_json(api.stored));

    overlay.primary(); // Done
    drain();
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: after an app restart with no reboot the routine does not go on",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    HistoryDbAPI api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    client.clear_gcode_script_history();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    SetupDoneGuard setup(true);

    // The app crashed or updated a minute after asking; the printer never went off.
    client.simulate_host_booted(3600.0);
    api.stored =
        history_to_json(History{}, ResumePoint{"extruder_calibration", 0, 2,
                                               static_cast<int64_t>(std::time(nullptr)) - 60});
    auto& history = CalibrationHistory::instance();
    history.clear();
    history.load(api);
    drain();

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
    drain();
    process_lvgl(50);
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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: during setup a waiting routine stays shut and its tile opens it",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    HistoryDbAPI api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    SetupDoneGuard setup(false);

    api.stored = history_to_json(History{}, ResumePoint{"extruder_calibration", 0, 2});
    auto& history = CalibrationHistory::instance();
    history.clear();
    history.load(api);
    drain();
    auto& overlay = helix::ui::get_calibration_routine_overlay();
    CHECK_FALSE(overlay.resume_shown());

    // The routine's tile leads to the page instead.
    REQUIRE(overlay.open("extruder_calibration"));
    drain();
    CHECK(overlay.resume_shown());

    overlay.back(); // gives the routine up
    drain();
    process_lvgl(50);
    CHECK_FALSE(history.resume());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: a motor run that fails with the firmware waiting offers a "
                 "Klipper restart, never M112",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    HeldAPI api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("motor_calibration"));
    drain();
    api.hold = true;
    overlay.start();
    REQUIRE(api.held.size() == 1);
    api.held[0].ok(); // M84
    drain();
    overlay.primary(); // Calibrate, at the hand move
    drain();
    REQUIRE(api.held.size() == 2);
    console(client, kMotorWaits);
    api.held[1].ok();
    drain();
    REQUIRE(api.held.size() == 3);
    // The firmware now waits, and the run that should calibrate fails.
    console(client, "!! X offset calibration failed");
    api.held[2].ok();
    drain();
    CHECK_FALSE(overlay.busy());

    overlay.primary(); // Restart Klipper
    drain();
    process_lvgl(50);
    CHECK(api.klipper_restarts == 1);
    CHECK(api.emergency_stops == 0);
    const auto sent = api.held_gcodes();
    CHECK(std::find(sent.begin(), sent.end(), "M112") == sent.end());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: a mock power cycle brings the extruder routine to its offset "
                 "stage",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    client.connect("ws://mock/websocket", []() {}, []() {});
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    auto& net = get_printer_state().network_state();
    lv_subject_t* connection = net.get_printer_connection_state_subject();
    const auto connected_and_ready = [&](double eventtime) {
        net.apply_webhooks(json{{"state", "ready"}}, eventtime, false, net.klippy_epoch());
        net.mark_klippy_state_live();
        lv_subject_set_int(connection, static_cast<int>(ConnectionState::CONNECTED));
    };
    // The API sends to a connected client only with its own state's Klipper ready.
    state.set_klippy_state_sync(helix::KlippyState::READY);
    connected_and_ready(1.0);
    client.clear_gcode_script_history();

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
    net.reset_klippy_state_freshness();
    lv_subject_set_int(connection, static_cast<int>(ConnectionState::DISCONNECTED));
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
        net.reset_klippy_state_freshness();
        lv_subject_set_int(connection, static_cast<int>(ConnectionState::DISCONNECTED));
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
    drain();
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: a command whose answer the connection lost goes on after the "
                 "reconnect",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    HeldAPI api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    auto& net = get_printer_state().network_state();
    lv_subject_t* connection = net.get_printer_connection_state_subject();
    const auto connected_and_ready = [&](double eventtime) {
        net.apply_webhooks(json{{"state", "ready"}}, eventtime, false, net.klippy_epoch());
        net.mark_klippy_state_live();
        lv_subject_set_int(connection, static_cast<int>(ConnectionState::CONNECTED));
    };
    connected_and_ready(1.0);

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("cutter"));
    drain();
    api.hold = true;
    overlay.start();
    REQUIRE(api.held.size() == 1);
    // The drop as the real client delivers it: the new session first, then
    // every pending request fails with CONNECTION_LOST.
    net.reset_klippy_state_freshness();
    lv_subject_set_int(connection, static_cast<int>(ConnectionState::DISCONNECTED));
    MoonrakerError lost;
    lost.type = MoonrakerErrorType::CONNECTION_LOST;
    api.held[0].err(lost);
    drain();
    CHECK(api.held.size() == 1);
    REQUIRE(overlay.busy());
    connected_and_ready(2.0);
    drain();
    REQUIRE(api.held.size() == 2);
    CHECK(api.held[1].gcode == "M400");
    api.held[1].ok();
    drain();
    CHECK_FALSE(overlay.busy());
    CHECK(api.emergency_stops == 0);
    overlay.primary(); // Done
    drain();
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "routine screen: a print started at the hand move holds the motor command",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    client.clear_gcode_script_history();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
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
    drain();
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "mock: HELIX_MOCK_CALIBRATION_HISTORY seeds the record the history store reads",
                 "[calibration_routines][calibration_history]") {
    helix::test::ScopedTempDir dir("helix-cal-history");
    const std::string path = dir.file("history.json");
    std::ofstream(path) << history_to_json(History{}, ResumePoint{"cutter", 0, 1}).dump();
    helix::ScopedEnv env("HELIX_MOCK_CALIBRATION_HISTORY", path.c_str());
    // The mock reads the knob when it is built.
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    CalibrationHistory history;
    history.load(api);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(history.loaded());
    REQUIRE(history.resume());
    CHECK(*history.resume() == ResumePoint{"cutter", 0, 1});
}

// ---------------------------------------------------------------------------
// The cutter search's progress, from the console lines of a real K2 run
// ---------------------------------------------------------------------------

namespace {

const ProgressSource& cutter_progress() {
    const auto r = routine_of("cutter");
    REQUIRE(r.variants[0].actions[0].progress);
    return *r.variants[0].actions[0].progress;
}

constexpr ProgressRange kCutterRange{-5.0, -9.5};

} // namespace

TEST_CASE("routines: the cutter search is placed by the stroke's X between the range ends",
          "[calibration_routines][cutter_progress]") {
    const auto& src = cutter_progress();
    auto at = [&](const char* line) { return progress_fraction(src, line, kCutterRange); };

    CHECK(*at("// Cut calibration: probing X=-5.0000") == Catch::Approx(0.0));
    CHECK(*at("// Cut calibration: probing X=-7.0000") == Catch::Approx(2.0 / 4.5));
    CHECK(*at("// Cut calibration: probing X=-9.1000") == Catch::Approx(4.1 / 4.5));
    CHECK(*at("// Cut calibration complete: first_hit_x=-9.0000 second_hit_x=-9.1000 "
              "cut_pos_offset=0.4000 saved_cut_pos_x=-8.7000") == 1.0);
}

TEST_CASE("routines: lines that are not strokes place nothing",
          "[calibration_routines][cutter_progress]") {
    const auto& src = cutter_progress();
    for (const char* line : {"// Cut calibration: first protection hit at X=-9.0000",
                             "// Cut calibration: second protection hit at X=-9.1000",
                             "// Config update without restart successful",
                             "// Cut calibration saved cut_pos_x=-8.7000",
                             "// Klipper state: Ready", "// Cut calibration: probing X=", ""}) {
        INFO(line);
        CHECK_FALSE(progress_fraction(src, line, kCutterRange));
    }
    CHECK_FALSE(progress_fraction(src, "// Cut calibration: probing X=-7.0", {-5.0, -5.0}));
}

TEST_CASE("routines: a stroke past either end of the range stays within 0 to 1",
          "[calibration_routines][cutter_progress]") {
    const auto& src = cutter_progress();
    CHECK(*progress_fraction(src, "// Cut calibration: probing X=-12.0", kCutterRange) == 1.0);
    CHECK(*progress_fraction(src, "// Cut calibration: probing X=-1.0", kCutterRange) == 0.0);
}

TEST_CASE("routines: the cutter's range is read from the box config, else the fallbacks",
          "[calibration_routines][cutter_progress]") {
    const auto& src = cutter_progress();
    SECTION("text values, as configfile.config holds them") {
        const auto r = progress_range(
            src, json{{"box", {{"pre_cut_cal_pos_x", "-4.0"}, {"check_cut_pos_x_min", "-8.0"}}}});
        CHECK(r.start == -4.0);
        CHECK(r.end == -8.0);
    }
    SECTION("number values, as configfile.settings holds them") {
        const auto r = progress_range(
            src, json{{"box", {{"pre_cut_cal_pos_x", -4.0}, {"check_cut_pos_x_min", -8.0}}}});
        CHECK(r.start == -4.0);
        CHECK(r.end == -8.0);
    }
    SECTION("no box section") {
        const auto r = progress_range(src, json::object());
        CHECK(r.start == -5.0);
        CHECK(r.end == -9.5);
    }
    SECTION("one key missing") {
        const auto r = progress_range(src, json{{"box", {{"pre_cut_cal_pos_x", "-4.0"}}}});
        CHECK(r.start == -4.0);
        CHECK(r.end == -9.5);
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

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: an action without a progress source ignores stroke lines",
                 "[calibration_routines][cutter_progress]") {
    api.hold = true;
    run(routine_of("belt_tension"), 0);
    settle();
    const size_t before = progress.size();
    console(client, "// Cut calibration: probing X=-7.0000");
    settle();
    CHECK(progress.size() == before);
}

TEST_CASE_METHOD(RoutineFixture, "scripted: a lost cutter command does not take the bar back to 0",
                 "[calibration_routines][cutter_progress]") {
    api.hold = true;
    run(routine_of("cutter"), 0);
    settle();
    console(client, "// Cut calibration: probing X=-7.0000");
    settle();
    REQUIRE(progress.back().percent == 44);

    api.held[0].err(MoonrakerError::timeout("printer.gcode.script", api.held[0].timeout_ms));
    settle();
    CHECK(progress.back().percent >= 44);
}
