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
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "scripted_step.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <functional>
#include <optional>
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

// ---------------------------------------------------------------------------
// The table: which printer offers which routine
// ---------------------------------------------------------------------------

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

TEST_CASE("routines: none on a printer no provider row matches", "[calibration_routines]") {
    // Stock K2 firmware publishes the same objects and macros; its commands
    // are not confirmed on hardware, so it has no row yet.
    const PrinterDiscovery stock = from_capture("creality_k2_plus_jacobean", false);
    CHECK(available_routines(stock).empty());
    // Kalico on any other printer.
    CHECK(available_routines(printer_with({"box", "gcode_macro BELT_TENSION", "stepper_x"}, true))
              .empty());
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

// ---------------------------------------------------------------------------
// ScriptedStep
// ---------------------------------------------------------------------------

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
    void keep_armed(bool armed, const std::string& routine, size_t variant) override {
        armed_for = armed ? std::optional<std::pair<std::string, size_t>>({routine, variant})
                          : std::nullopt;
    }
    bool firmware_waits_for(const std::string& routine, size_t variant) const override {
        return armed_for && armed_for->first == routine && armed_for->second == variant;
    }
    void cancel() override {
        answer = nullptr;
        back = nullptr;
        ++cancels;
    }

    std::optional<RoutineAction> prompted;
    std::function<void()> answer;
    std::optional<ResumePoint> kept;
    int keeps = 0;
    std::function<void()> back;
    int cancels = 0;
    std::optional<std::pair<std::string, size_t>> armed_for;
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
    bool hold = false;
    std::vector<Held> held;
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
    // The first run switches the motors off; the second waits for the tap.
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=Y"});
    REQUIRE(host.prompted);
    CHECK(host.prompted->art == RoutineArt::Hands);
    CHECK_FALSE(outcome);

    host.answer();
    settle();
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=Y", "MOTOR_CALIBRATE AXIS=Y"});
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
    CHECK(outcome->result.summary == "Y motor");
    // Each action reported its share of the bar, in order.
    REQUIRE(progress.size() == 3);
    CHECK(progress.front().percent < progress.back().percent);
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
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=X"});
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
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=X"});
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: abort while Klipper runs a command sends M112 and a firmware restart",
                 "[calibration_routines]") {
    run(routine_of("cutter"), 0);
    // Klipper's answer is still queued: the command counts as running.
    REQUIRE(step->abort_restarts_firmware());
    step->abort();
    // The restart runs inside M112's success callback.
    CHECK(client.get_klippy_state() == MoonrakerClientMock::KlippyState::STARTUP);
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
    CHECK(*host.kept == ResumePoint{"extruder_calibration", 0, 2});
    REQUIRE(host.back);
    CHECK_FALSE(outcome);

    host.back();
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

TEST_CASE("power cycle latch: only a dropped connection counts as the power going",
          "[calibration_routines]") {
    PowerCycleLatch latch;
    CHECK_FALSE(latch.update(true, true));
    // A Klipper or firmware restart: Klipper goes down, the connection stays.
    CHECK_FALSE(latch.update(true, false));
    CHECK_FALSE(latch.update(true, true));
    // The power goes: the connection drops, then comes back before Klipper.
    CHECK_FALSE(latch.update(false, false));
    CHECK_FALSE(latch.update(true, false));
    CHECK(latch.update(true, true));
    latch.reset();
    CHECK_FALSE(latch.update(true, true));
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

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: the motor's first run leaves the firmware armed until the second",
                 "[calibration_routines]") {
    run(routine_of("motor_calibration"), 0);
    CHECK_FALSE(step->firmware_armed());
    settle();
    REQUIRE(host.answer);
    CHECK(step->firmware_armed());
    // Kept, so a later session knows.
    REQUIRE(host.armed_for);
    CHECK(*host.armed_for == std::pair<std::string, size_t>{"motor_calibration", 0});
    host.answer();
    settle();
    REQUIRE(outcome);
    CHECK_FALSE(step->firmware_armed());
    CHECK_FALSE(host.armed_for);
}

TEST_CASE_METHOD(RoutineFixture,
                 "scripted: a motor the firmware already waits on goes straight to the hand move",
                 "[calibration_routines]") {
    // An earlier session ran the first run for the Y motor and the app restarted.
    host.armed_for = std::pair<std::string, size_t>{"motor_calibration", 1};
    run(routine_of("motor_calibration"), 1);
    settle();
    // No first run: sent again, it would calibrate at once.
    CHECK(sent().empty());
    REQUIRE(host.prompted);
    CHECK(host.prompted->art == RoutineArt::Hands);
    // Stop here still leaves the firmware waiting.
    CHECK(step->firmware_armed());
    host.answer();
    settle();
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=Y"});
    REQUIRE(outcome);
    CHECK(outcome->kind == StepOutcome::Kind::Finished);
    CHECK_FALSE(host.armed_for);
}

TEST_CASE_METHOD(RoutineFixture, "scripted: a hold kept for another motor is not this one's",
                 "[calibration_routines]") {
    host.armed_for = std::pair<std::string, size_t>{"motor_calibration", 0};
    run(routine_of("motor_calibration"), 1);
    settle();
    CHECK(sent() == std::vector<std::string>{"MOTOR_CALIBRATE AXIS=Y"});
    REQUIRE(host.armed_for);
    CHECK(host.armed_for->second == 1);
}

TEST_CASE("armed routine: only a restart seen under a live connection clears it",
          "[calibration_routines]") {
    helix::ui::KlipperRestartWatch watch;
    // The placeholder state a connection starts with is no restart.
    CHECK_FALSE(watch.update(true, false, false));
    CHECK_FALSE(watch.update(true, true, true));
    // RESTART or FIRMWARE_RESTART: ready, then not, connection up.
    CHECK(watch.update(true, true, false));
    CHECK_FALSE(watch.update(true, true, false));
    CHECK_FALSE(watch.update(true, true, true));
    // A dropped connection forgets the ready; Klipper starting on reconnect is no restart.
    CHECK_FALSE(watch.update(false, true, false));
    CHECK_FALSE(watch.update(true, true, false));

    using helix::ui::host_rebooted_since;
    CHECK(host_rebooted_since(5000.0, 120.0));
    CHECK_FALSE(host_rebooted_since(5000.0, 6000.0));
    CHECK_FALSE(host_rebooted_since(0.0, 120.0));
    CHECK_FALSE(host_rebooted_since(5000.0, 0.0));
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

    const ArmedRoutine armed{"motor_calibration", 1, "2026-12-03 20:00:00", 5123.5};
    const json with_armed = history_to_json(h, std::nullopt, armed);
    CHECK(armed_from_json(with_armed) == armed);
    CHECK_FALSE(armed_from_json(doc));
    json bad_armed = with_armed;
    bad_armed["armed"]["klippy_eventtime"] = "soon";
    CHECK_FALSE(armed_from_json(bad_armed));
}

// ---------------------------------------------------------------------------
// The routine screen
// ---------------------------------------------------------------------------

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

    // What the history holds after the power cycle restarted the app.
    api.stored = history_to_json(History{}, ResumePoint{"extruder_calibration", 0, 2});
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
                 "routine screen: stopping an armed motor run offers the Klipper restart that "
                 "clears it",
                 "[calibration_routines][calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24, 1000.0);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    ScreenGlobalsGuard globals;
    set_moonraker_api(&api);
    get_printer_state().init_subjects(false);
    get_printer_state().set_hardware(kalico_k2());
    helix::ui::init_calibration_routine_handlers();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

    auto& overlay = helix::ui::get_calibration_routine_overlay();
    REQUIRE(overlay.open("motor_calibration"));
    drain();
    overlay.start();
    drain();
    // At the hand-move prompt: the firmware waits for the second run.
    REQUIRE(overlay.busy());
    overlay.stop();
    drain();
    REQUIRE(Modal::get_top() != nullptr);
    CHECK(client.get_klippy_state() == MoonrakerClientMock::KlippyState::READY);
    helix::test::answer_top_modal("btn_primary"); // Restart Klipper
    drain();
    CHECK(client.get_klippy_state() == MoonrakerClientMock::KlippyState::STARTUP);
    CHECK_FALSE(overlay.busy());

    overlay.primary(); // Done
    drain();
    for (int i = 0; i < 200 && client.get_klippy_state() != MoonrakerClientMock::KlippyState::READY;
         ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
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
