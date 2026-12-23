// SPDX-License-Identifier: GPL-3.0-or-later

// The guided run's real finish against the mock printer: Save all is one
// SAVE_CONFIG through SaveConfigWatch, and the history is written only once
// Klipper is back from the restart that save causes; Discard all is one host
// RESTART, which drops what the steps staged, and writes nothing.

#include "ui_calibration_run_overlay.h"
#include "ui_panel_bed_mesh.h"

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "calibration_run.h"
#include "calibration_run_steps.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::calibration;

namespace {

StepInfo step_info(StepKind kind, const char* id, const char* name) {
    StepInfo info;
    info.kind = kind;
    info.id = id;
    info.name = name;
    return info;
}

/// A step that finishes as soon as it starts, with what a heater step measures.
class InstantStep : public CalibrationStep {
  public:
    const StepInfo& info() const override {
        return info_;
    }
    void start(StepContext& ctx) override {
        ctx.done(StepOutcome::finished({"Nozzle PID", {{"kp", 22.1}}}));
    }
    void abort() override {}

  private:
    StepInfo info_ = step_info(StepKind::Heaters, "heaters", "Heaters");
};

class FinishFixture : public LVGLTestFixture {
  public:
    FinishFixture() : client(MoonrakerClientMock::PrinterType::VORON_24, 100.0) {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        // SaveConfigWatch observes the process-wide PrinterState's klippy subject.
        get_printer_state().init_subjects(false);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(client, state);
        CalibrationHistory::instance().clear();
        finisher = std::make_unique<MoonrakerRunFinisher>(*api);
    }

    void start(std::vector<std::unique_ptr<CalibrationStep>> steps,
               std::function<void()> on_change = nullptr) {
        run = std::make_unique<CalibrationRun>(*api, std::move(steps), std::move(on_change));
        run->start();
    }

    /// A finished run waiting for Save or Discard.
    void finished_run() {
        std::vector<std::unique_ptr<CalibrationStep>> steps;
        steps.push_back(std::make_unique<InstantStep>());
        start(std::move(steps));
        REQUIRE(run->can_save());
        client.clear_gcode_script_history();
    }
    ~FinishFixture() override {
        run.reset();
        finisher.reset();
        CalibrationHistory::instance().clear();
        client.stop_temperature_simulation();
        client.disconnect();
        api.reset();
    }

    size_t sent(const std::string& script) const {
        const auto& h = client.gcode_script_history();
        return static_cast<size_t>(std::count(h.begin(), h.end(), script));
    }

    MoonrakerClientMock client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    std::unique_ptr<CalibrationRun> run;
    std::unique_ptr<MoonrakerRunFinisher> finisher;
};

} // namespace

TEST_CASE_METHOD(FinishFixture,
                 "save all is one SAVE_CONFIG, and the history waits for Klipper to come back",
                 "[calibration_run][save_config_policy]") {
    finished_run();
    run->save_all(*finisher);
    REQUIRE(wait_until([&] { return sent("SAVE_CONFIG") == 1; }, 3000));
    process_lvgl(50);
    // The save's reply is dropped by its restart: nothing is known yet.
    CHECK(run->phase() == RunPhase::Saving);
    CHECK(CalibrationHistory::instance().entry("heaters") == nullptr);

    get_printer_state().set_klippy_state_sync(KlippyState::STARTUP);
    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    REQUIRE(wait_until([&] { return run->phase() == RunPhase::Saved; }, 3000));

    const HistoryEntry* saved = CalibrationHistory::instance().entry("heaters");
    REQUIRE(saved != nullptr);
    CHECK(saved->summary == "Nozzle PID");
    CHECK(sent("SAVE_CONFIG") == 1);
}

TEST_CASE_METHOD(FinishFixture, "discard all restarts Klipper, dropping what was staged",
                 "[calibration_run][expectedrestart]") {
    finished_run();
    // What a step leaves behind: a value staged for the next SAVE_CONFIG.
    client.send_jsonrpc(
        "printer.gcode.script", nlohmann::json{{"script", "Z_OFFSET_APPLY_PROBE"}},
        [](const nlohmann::json&) {}, [](const MoonrakerError&) {});
    REQUIRE(client.impl().save_config_pending());

    run->discard_all(*finisher);
    REQUIRE(wait_until([&] { return run->phase() == RunPhase::Discarded; }, 3000));

    CHECK_FALSE(client.impl().save_config_pending());
    CHECK(sent("SAVE_CONFIG") == 0);
    CHECK(CalibrationHistory::instance().entry("heaters") == nullptr);
}

TEST_CASE_METHOD(FinishFixture,
                 "the heater and input shaper steps tell the live card what runs and save nothing",
                 "[calibration_run][calibration_live]") {
    StepInfo heaters = step_info(StepKind::Heaters, "heaters", "Heaters");
    // The bed is calibrated only when the pick tunes it.
    heaters.tunes_bed = GENERATE(false, true);
    std::vector<std::unique_ptr<CalibrationStep>> steps;
    steps.push_back(make_run_step(heaters));
    steps.push_back(
        make_run_step(step_info(StepKind::InputShaper, "input_shaper", "Input shaper")));
    REQUIRE(steps[0]);
    REQUIRE(steps[1]);
    std::map<std::string, int> heater_targets;
    std::set<char> swept_axes;
    client.clear_gcode_script_history();
    start(std::move(steps), [&] {
        const int c = run ? run->current() : -1;
        if (c < 0) {
            return;
        }
        const auto& live = run->entries()[static_cast<size_t>(c)].progress.live;
        if (!live.heater.empty()) {
            heater_targets[live.heater] = live.target_c;
        }
        if (live.sweep_hz > 0.0f) {
            swept_axes.insert(live.axis);
        }
    });

    REQUIRE(wait_until([&] { return run->phase() == RunPhase::Results; }, 30000));
    for (const auto& e : run->entries()) {
        INFO(e.step->info().id << ": " << e.message);
        CHECK(e.status == StepStatus::Finished);
    }
    // The run's step list and results table read the method per heater; the
    // tuned numbers stay in the summary the history keeps.
    CHECK(run->entries()[0].result.brief.find("nozzle PID") == 0);
    CHECK((run->entries()[0].result.brief == "nozzle PID") == !heaters.tunes_bed);
    CHECK(run->entries()[0].result.summary.find("Nozzle ") == 0);
    REQUIRE(heater_targets.count("extruder") == 1);
    CHECK(heater_targets["extruder"] == kRunNozzleTempC);
    REQUIRE(heater_targets.count("heater_bed") == (heaters.tunes_bed ? 1u : 0u));
    if (heaters.tunes_bed) {
        CHECK(heater_targets["heater_bed"] == kRunBedTempC);
    }
    CHECK(swept_axes == std::set<char>{'X', 'Y'});
    const auto& sent_scripts = client.gcode_script_history();
    CHECK(std::any_of(sent_scripts.begin(), sent_scripts.end(), [](const std::string& g) {
        return g.find("PID_CALIBRATE") != std::string::npos ||
               g.find("MPC_CALIBRATE") != std::string::npos;
    }));
    CHECK(std::none_of(sent_scripts.begin(), sent_scripts.end(), [](const std::string& g) {
        return g.find("SAVE_CONFIG") != std::string::npos;
    }));
}

namespace {
bool sent_any(const MoonrakerClientMock& client, const char* word) {
    const auto& h = client.gcode_script_history();
    return std::any_of(h.begin(), h.end(),
                       [word](const std::string& g) { return g.find(word) != std::string::npos; });
}
} // namespace

TEST_CASE_METHOD(FinishFixture, "stopping the heaters before their calibration runs sends no M112",
                 "[calibration_run]") {
    std::vector<std::unique_ptr<CalibrationStep>> steps;
    steps.push_back(make_run_step(step_info(StepKind::Heaters, "heaters", "Heaters")));
    client.clear_gcode_script_history();
    start(std::move(steps)); // the control-type query is in flight
    REQUIRE(run->phase() == RunPhase::Running);

    run->stop();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(50);
    CHECK(client.get_klippy_state() == MoonrakerClientMock::KlippyState::READY);
    CHECK_FALSE(sent_any(client, "PID_CALIBRATE"));
    CHECK_FALSE(sent_any(client, "MPC_CALIBRATE"));
    CHECK(run->entries()[0].status == StepStatus::Aborted);
}

TEST_CASE_METHOD(FinishFixture,
                 "stopping a bed mesh while it prepares sends no M112 and turns its heat off",
                 "[calibration_run]") {
    std::vector<std::unique_ptr<CalibrationStep>> steps;
    steps.push_back(make_run_step(step_info(StepKind::BedMesh, "bed_mesh", "Bed mesh")));
    client.clear_gcode_script_history();
    start(std::move(steps));
    // One pass: the stored meshes are read and the preheat begins.
    helix::ui::UpdateQueue::instance().drain();
    auto& panel = get_global_bed_mesh_panel();
    REQUIRE(panel.holds_owned_heat());
    REQUIRE_FALSE(panel.calibration_command_sent());

    // The heaters go off at once only with the printer connected.
    lv_subject_t* link = get_printer_state().network_state().get_printer_connection_state_subject();
    const int was = lv_subject_get_int(link);
    lv_subject_set_int(link, static_cast<int>(ConnectionState::CONNECTED));
    run->stop();
    CHECK_FALSE(panel.holds_owned_heat());
    lv_subject_set_int(link, was);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(50);
    CHECK(client.get_klippy_state() == MoonrakerClientMock::KlippyState::READY);
    CHECK_FALSE(sent_any(client, "BED_MESH_CALIBRATE"));
    CHECK(run->entries()[0].status == StepStatus::Aborted);
    // The panel is process-wide; it must not keep this fixture's API.
    panel.set_api(nullptr);
}

TEST_CASE("the results button and the stop confirmation announce a restart only when one happens",
          "[calibration_run]") {
    using helix::ui::results_primary_label;
    CHECK(results_primary_label(true, false, true) == "Save and restart Klipper");
    CHECK(results_primary_label(true, true, true) == "Save and restart Klipper");
    CHECK(results_primary_label(true, true, false) == "Save");
    CHECK(results_primary_label(false, true, false) == "Done");
    CHECK(results_primary_label(false, false, true) == "Done");

    using Effect = CalibrationRun::StopEffect;
    struct Row {
        Effect effect;
        bool restarts;
        bool drops;
    };
    const Row rows[] = {{Effect::EndsStep, false, false},
                        {Effect::Restarts, true, false},
                        {Effect::RestartDropsResults, true, true}};
    for (const auto& row : rows) {
        const std::string message = helix::ui::stop_confirm_message(row.effect);
        INFO(message);
        CHECK((message.find("restarts") != std::string::npos) == row.restarts);
        CHECK((message.find("drops the results") != std::string::npos) == row.drops);
    }
    // Stopping while the printer finishes a failed step's command stops nothing in it.
    const std::string finishes = helix::ui::stop_confirm_message(Effect::PrinterFinishes);
    CHECK(finishes.find("stops") == std::string::npos);
    CHECK(finishes.find("finishes the command") != std::string::npos);
}

TEST_CASE_METHOD(FinishFixture,
                 "the results' BEFORE is the saved value each step started from, per heater",
                 "[calibration_run]") {
    const StepInfo z = step_info(StepKind::ZOffset, "z_offset", "Z offset");
    CalibrationHistory::instance().record(*api, "z_offset", "-1.200 mm", {{"z_offset", -1.2}});
    CHECK(helix::ui::run_before_text(z, -1850) == "-1.850 mm");
    // An untuned probe reads zero: the history says what it last was.
    CHECK(helix::ui::run_before_text(z, 0) == "-1.200 mm");

    // An MPC heater's model is what MPC_CALIBRATE saved.
    const nlohmann::json mpc = {{"control", "mpc"},
                                {"block_heat_capacity", 18.4},
                                {"sensor_responsiveness", 0.12},
                                {"ambient_transfer", 0.09}};
    const nlohmann::json pid = {{"control", "pid_v"}};
    struct Row {
        const char* name;
        std::vector<std::string> heaters;
        nlohmann::json config; // empty: an untuned printer
        bool tunes_bed;
        bool last_run; // the history holds a PID/PID run
        const char* before;
    };
    const Row rows[] = {
        {"from the config when the history has nothing",
         {"extruder", "heater_bed"},
         {{"extruder", pid}, {"heater_bed", mpc}},
         true,
         false,
         "nozzle PID · bed MPC"},
        {"from the last run, heater by heater",
         {"extruder", "heater_bed"},
         {{"extruder", pid}, {"heater_bed", mpc}},
         true,
         true,
         "nozzle PID · bed PID"},
        {"a run that leaves the bed out has only the nozzle",
         {"extruder", "heater_bed"},
         {{"extruder", pid}, {"heater_bed", mpc}},
         false,
         false,
         "nozzle PID"},
        {"a printer without a heated bed has only the nozzle",
         {"extruder"},
         {{"extruder", mpc}},
         true,
         false,
         "nozzle MPC"},
        {"an untuned printer is not set", {}, {}, true, false, "not set"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CalibrationHistory::instance().clear();
        if (row.last_run) {
            CalibrationHistory::instance().record(
                *api, "heaters", "Nozzle 22.1 / 1.08 / 113 · Bed 70.0 / 1.20 / 900",
                {{"extruder", {{"control", "pid"}}}, {"heater_bed", {{"control", "pid"}}}});
        }
        helix::PrinterDiscovery hw;
        if (!row.heaters.empty()) {
            hw.parse_objects(nlohmann::json(row.heaters));
            hw.parse_calibration_in_config(row.config);
        }
        get_printer_state().set_hardware(hw);
        StepInfo heaters = step_info(StepKind::Heaters, "heaters", "Heaters");
        heaters.tunes_bed = row.tunes_bed;
        CHECK(helix::ui::run_before_text(heaters, 0) == row.before);
    }
    get_printer_state().set_hardware(helix::PrinterDiscovery{});
}

TEST_CASE_METHOD(LVGLTestFixture, "the busy watch answers on a READY Klipper's idle report only",
                 "[calibration_run]") {
    PrinterState state;
    state.init_subjects(false);
    state.set_klippy_state_sync(KlippyState::READY);
    lv_subject_t* printing = state.calibration_state().get_idle_timeout_printing_subject();
    lv_subject_set_int(printing, 1);
    auto watch = make_printer_busy_watch(state);
    CHECK(watch->busy());
    int idle = 0;
    int gave_up = 0;
    watch->when_idle([&]() { ++idle; }, 60000, [&](bool) { ++gave_up; });
    process_lvgl(1500);
    CHECK(idle == 0);

    // A report that goes idle and busy again between two reads is no answer.
    lv_subject_set_int(printing, 0);
    lv_subject_set_int(printing, 1);
    process_lvgl(1500);
    CHECK(idle == 0);

    // A shutdown zeroes the busy flag before the run hears Klipper went down.
    state.set_klippy_state_sync(KlippyState::SHUTDOWN);
    lv_subject_set_int(printing, 0);
    process_lvgl(2500);
    CHECK(idle == 0);

    state.set_klippy_state_sync(KlippyState::READY);
    lv_subject_set_int(printing, 0);
    process_lvgl(1500);
    CHECK(idle == 1);
    process_lvgl(1500);
    CHECK(idle == 1);
    CHECK(gave_up == 0);

    // A cancelled wait never answers.
    lv_subject_set_int(printing, 1);
    watch->when_idle([&]() { ++idle; }, 60000, [&](bool) { ++gave_up; });
    watch->cancel();
    lv_subject_set_int(printing, 0);
    process_lvgl(1500);
    CHECK(idle == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "the busy watch gives up at its ceiling", "[calibration_run]") {
    PrinterState state;
    state.init_subjects(false);
    state.set_klippy_state_sync(KlippyState::READY);
    lv_subject_t* printing = state.calibration_state().get_idle_timeout_printing_subject();
    lv_subject_set_int(printing, 1);
    auto watch = make_printer_busy_watch(state);
    std::optional<bool> still_busy;
    bool idle = false;
    watch->when_idle([&]() { idle = true; }, 5000, [&](bool busy) { still_busy = busy; });
    process_lvgl(3000);
    CHECK_FALSE(still_busy);
    process_lvgl(3000);
    REQUIRE(still_busy);
    CHECK(*still_busy);
    CHECK_FALSE(idle);
}

TEST_CASE("a run holds the screen up only while its steps run with sleep-while-printing off",
          "[calibration_run]") {
    using helix::display_awake_hold;
    REQUIRE_FALSE(display_awake_hold().is_held());
    {
        helix::ui::RunScreenHold hold;
        hold.update(RunPhase::Running, /*sleep_while_printing=*/true);
        CHECK_FALSE(display_awake_hold().is_held());
        hold.update(RunPhase::Running, /*sleep_while_printing=*/false);
        CHECK(display_awake_hold().is_held());
        hold.update(RunPhase::Running, false);
        hold.update(RunPhase::Results, false);
        CHECK_FALSE(display_awake_hold().is_held());
        hold.update(RunPhase::Running, false);
        hold.release();
        CHECK_FALSE(display_awake_hold().is_held());
        hold.update(RunPhase::Running, false);
    }
    // Closing the run lets the screen sleep again.
    CHECK_FALSE(display_awake_hold().is_held());
}
