// SPDX-License-Identifier: GPL-3.0-or-later

// The guided calibration run: which steps it offers and in what order, what it
// asks the owner to have ready, and the runner that takes the picked steps to
// one save or one discard.

#include "../lvgl_test_fixture.h"
#include "calibration_catalog.h"
#include "calibration_config_results.h"
#include "calibration_run.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "z_offset_persistence.h"
#include "z_offset_utils.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
using helix::ZOffsetCalibrationStrategy;

namespace {

std::vector<std::string> ids(const std::vector<StepInfo>& steps) {
    std::vector<std::string> out;
    for (const auto& s : steps) {
        out.emplace_back(s.id);
    }
    return out;
}

/// Every capability the catalog knows, so every step applies.
CatalogInputs everything() {
    CatalogInputs in;
    in.has_probe = true;
    in.has_bed_mesh = true;
    in.has_accelerometer = true;
    in.routines = {"motor_calibration", "extruder_calibration", "belt_tension", "cutter",
                   "probe_scan_calibration"};
    in.has_pa_cal = true;
    in.has_tool_offset_cal = true;
    in.has_screws_tilt = true;
    in.has_stepper_resonance_cal = true;
    in.supports_belt_compare = true;
    in.supports_ripple_check = true;
    return in;
}

StepInfo step(StepKind kind, const char* id, PrereqSet prereqs = kPrereqNone) {
    StepInfo s;
    s.kind = kind;
    s.id = id;
    s.name = id;
    s.prereqs = prereqs;
    return s;
}

/// A step the test finishes by hand.
class FakeStep : public CalibrationStep {
  public:
    explicit FakeStep(const char* id) : info_(step(StepKind::Heaters, id)) {}
    const StepInfo& info() const override {
        return info_;
    }
    void start(StepContext& ctx) override {
        ctx_ = &ctx;
        ++starts;
        if (immediate) {
            ctx.done(*immediate);
        }
    }
    void abort() override {
        ++aborts;
        if (ctx_) {
            ctx_->done(StepOutcome::aborted());
        }
    }
    bool abort_restarts_firmware() const override {
        return restarts_on_abort;
    }
    bool restores_on_discard() const override {
        return restorable;
    }
    void recheck_after_wait(helix::IMoonrakerAPI&,
                            std::function<void(std::optional<StepOutcome>)> done) override {
        done(late);
    }
    void restore(helix::IMoonrakerAPI&, std::function<void(std::string)> done) override {
        ++restores;
        restored = std::move(done);
    }
    void finish(const std::string& summary) {
        ctx_->done(StepOutcome::finished({summary, {{"v", summary}}}));
    }
    void fail(const std::string& why) {
        ctx_->done(StepOutcome::failed(why));
    }

    StepInfo info_;
    StepContext* ctx_ = nullptr;
    int starts = 0;
    int aborts = 0;
    bool restarts_on_abort = false;
    bool restorable = false;
    int restores = 0;
    std::function<void(std::string)> restored;
    std::optional<StepOutcome> immediate;
    /// What the step's left-running command staged, found once the printer is idle.
    std::optional<StepOutcome> late;
};

class FakeFinisher : public RunFinisher {
  public:
    void save_all(helix::SharedCallback<void()> on_saved,
                  helix::SharedCallback<void(const std::string&)> on_failed) override {
        ++saves;
        saved = std::move(on_saved);
        failed = std::move(on_failed);
    }
    void discard_all(std::function<void()> on_done,
                     std::function<void(const std::string&)> on_failed) override {
        ++discards;
        discarded = std::move(on_done);
        discard_failed = std::move(on_failed);
    }
    void record(const StepInfo& s, const StepResult& r) override {
        recorded.push_back(std::string(s.id) + "=" + r.summary);
    }
    void read_pending(std::function<void(bool)> done) override {
        ++pending_reads;
        done(pending);
    }
    bool pending = true;
    int pending_reads = 0;
    int saves = 0;
    int discards = 0;
    std::vector<std::string> recorded;
    helix::SharedCallback<void()> saved;
    helix::SharedCallback<void(const std::string&)> failed;
    std::function<void()> discarded;
    std::function<void(const std::string&)> discard_failed;
};

/// Klipper's busy state as the test sets it; the wait it was handed, held.
class FakeBusyWatch : public PrinterBusyWatch {
  public:
    bool busy() const override {
        return printer_busy;
    }
    void when_idle(std::function<void()> idle, uint32_t ceiling,
                   std::function<void(bool)> gave_up) override {
        waiting = std::move(idle);
        giving_up = std::move(gave_up);
        ceiling_ms = ceiling;
    }
    void cancel() override {
        waiting = nullptr;
        giving_up = nullptr;
    }
    /// The wait passes its ceiling with the printer still busy.
    void time_out() {
        if (auto g = std::move(giving_up)) {
            waiting = nullptr;
            g(true);
        }
    }
    /// Klipper reports idle.
    void go_idle() {
        printer_busy = false;
        if (auto w = std::move(waiting)) {
            waiting = nullptr;
            w();
        }
    }
    bool printer_busy = false;
    std::function<void()> waiting;
    std::function<void(bool)> giving_up;
    uint32_t ceiling_ms = 0;
};

class RunFixture : public LVGLTestFixture {
  public:
    RunFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPI>(client, state);
    }
    ~RunFixture() override {
        run.reset();
        api.reset();
    }

    /// A run over @p n fake steps; the fakes stay reachable through steps.
    void make_run(size_t n) {
        std::vector<std::unique_ptr<CalibrationStep>> owned;
        static const char* kIds[] = {"a", "b", "c", "d"};
        for (size_t i = 0; i < n; ++i) {
            auto s = std::make_unique<FakeStep>(kIds[i]);
            fakes.push_back(s.get());
            owned.push_back(std::move(s));
        }
        run = std::make_unique<CalibrationRun>(*api, std::move(owned), [this]() { ++changes; });
    }
    StepStatus status_of(size_t i) const {
        return run->entries()[i].status;
    }

    MoonrakerClientMock client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    std::vector<FakeStep*> fakes;
    std::unique_ptr<CalibrationRun> run;
    int changes = 0;
};

} // namespace

TEST_CASE("a guided run offers Z offset, heaters, bed mesh and input shaper only",
          "[calibration_run]") {
    CHECK(ids(guided_run_steps(applicable_steps(everything()))) ==
          std::vector<std::string>{"z_offset", "heaters", "bed_mesh", "input_shaper"});
    // Without the hardware a step is not offered at all.
    CHECK(ids(guided_run_steps(applicable_steps(CatalogInputs{}))) ==
          std::vector<std::string>{"heaters"});
}

TEST_CASE("a guided run leaves out a step the printer runs only on request", "[calibration_run]") {
    CatalogInputs in = everything();
    in.tier_overrides = {{"bed_mesh", Tier::OnRequest}, {"heaters", Tier::Optional}};
    const auto steps = guided_run_steps(applicable_steps(in));
    CHECK(ids(steps) == std::vector<std::string>{"z_offset", "heaters", "input_shaper"});
    CHECK_FALSE(picked_by_default(steps[1]));
    CHECK(picked_by_default(steps[0]));
}

TEST_CASE("the hands-on Z offset runs first whatever order the steps arrive in",
          "[calibration_run]") {
    const std::vector<StepInfo> shuffled{
        step(StepKind::InputShaper, "input_shaper"), step(StepKind::BedMesh, "bed_mesh"),
        step(StepKind::ZOffset, "z_offset"), step(StepKind::Heaters, "heaters")};
    CHECK(ids(guided_run_steps(shuffled)) ==
          std::vector<std::string>{"z_offset", "heaters", "bed_mesh", "input_shaper"});
}

TEST_CASE("warming the bed first adds its priced warm-up to the Z offset step only",
          "[calibration_run]") {
    StepInfo zoffset = step(StepKind::ZOffset, "z_offset");
    zoffset.minutes = 5;
    StepInfo heaters = step(StepKind::Heaters, "heaters");
    heaters.minutes = 10;
    RunOptions warm;
    warm.zoffset_warm_bed = true;
    warm.zoffset_warm_bed_minutes = 4;

    const StepInfo warmed = with_run_options(zoffset, warm);
    CHECK(warmed.minutes == 9);
    CHECK(warmed.heats);
    CHECK(with_run_options(heaters, warm).minutes == 10);
    CHECK(total_minutes({warmed, heaters}) == 19);
    // The minutes count only while warming is on.
    RunOptions off = warm;
    off.zoffset_warm_bed = false;
    CHECK(with_run_options(zoffset, off).minutes == 5);
    CHECK_FALSE(with_run_options(zoffset, off).heats);
}

TEST_CASE("picking the bed adds its minutes to the Heaters step where the bed is a choice",
          "[calibration_run]") {
    StepInfo heaters = step(StepKind::Heaters, "heaters");
    heaters.minutes = 4;
    heaters.bed_minutes = 37;
    heaters.bed = BedTuning::Optional;
    RunOptions with_bed;
    with_bed.heaters_bed = true;

    const StepInfo picked = with_run_options(heaters, with_bed);
    CHECK(picked.tunes_bed);
    CHECK(picked.minutes == 41);
    CHECK_FALSE(with_run_options(heaters, RunOptions{}).tunes_bed);
    CHECK(with_run_options(heaters, RunOptions{}).minutes == 4);

    // A required bed is already in the step's minutes.
    heaters.bed = BedTuning::Required;
    heaters.tunes_bed = true;
    heaters.minutes = 41;
    CHECK(with_run_options(heaters, with_bed).minutes == 41);
    // No heated bed: nothing to add.
    heaters.bed = BedTuning::None;
    heaters.tunes_bed = false;
    heaters.minutes = 4;
    CHECK_FALSE(with_run_options(heaters, with_bed).tunes_bed);
    CHECK(with_run_options(heaters, with_bed).minutes == 4);
}

TEST_CASE("an optional Heaters step starts unticked", "[calibration_run]") {
    StepInfo heaters = step(StepKind::Heaters, "heaters");
    heaters.tier = Tier::Optional;
    CHECK_FALSE(picked_by_default(heaters));
    heaters.tier = Tier::Required;
    CHECK(picked_by_default(heaters));
}

TEST_CASE("the run counts down what is left of the running step, not its whole estimate",
          "[calibration_run]") {
    auto entry = [](int minutes, StepStatus status, int percent) {
        auto s = std::make_unique<FakeStep>("s");
        s->info_.minutes = minutes;
        CalibrationRun::Entry e;
        e.step = std::move(s);
        e.status = status;
        e.progress.percent = percent;
        return e;
    };
    std::vector<CalibrationRun::Entry> run;
    run.push_back(entry(5, StepStatus::Finished, -1));
    run.push_back(entry(10, StepStatus::Running, 50));
    run.push_back(entry(10, StepStatus::Pending, -1));
    CHECK(minutes_left(run[0]) == 0);
    CHECK(minutes_left(run[1]) == 5);
    CHECK(minutes_left(run[2]) == 10);
    CHECK(minutes_left(run) == 15);

    // Before the step reports a percentage, all of it is left; near its end, a minute.
    run[1].progress.percent = -1;
    CHECK(minutes_left(run) == 20);
    run[1].progress.percent = 99;
    CHECK(minutes_left(run[1]) == 1);
    // A step that ended counts nothing, whatever its last progress said.
    run[1].status = StepStatus::Failed;
    CHECK(minutes_left(run) == 10);
}

TEST_CASE("a warm-up's seconds round up to whole minutes", "[calibration_run]") {
    CHECK(heating_minutes(0.0f) == 0);
    CHECK(heating_minutes(-5.0f) == 0);
    CHECK(heating_minutes(1.0f) == 1);
    CHECK(heating_minutes(60.0f) == 1);
    CHECK(heating_minutes(61.0f) == 2);
}

TEST_CASE("before you start lists each prerequisite once with the steps that need it",
          "[calibration_run]") {
    CatalogInputs in = everything();
    in.z_strategy = ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    const auto picked = guided_run_steps(applicable_steps(in));
    const auto lines = prereq_lines(picked);
    REQUIRE(lines.size() == 4);
    CHECK(lines[0].prereq == kPrereqBedClear);
    CHECK(ids({*lines[0].for_steps[0], *lines[0].for_steps[1], *lines[0].for_steps[2]}) ==
          std::vector<std::string>{"z_offset", "bed_mesh", "input_shaper"});
    CHECK(lines[1].prereq == kPrereqBuildPlate);
    CHECK(lines[1].for_steps.size() == 3);
    CHECK(lines[2].prereq == kPrereqPaper);
    REQUIRE(lines[2].for_steps.size() == 1);
    CHECK(std::string(lines[2].for_steps[0]->id) == "z_offset");
    CHECK(lines[3].prereq == kPrereqAccelerometer);
}

TEST_CASE("a probe that touches with the nozzle asks for no paper", "[calibration_run]") {
    CatalogInputs in = everything();
    in.nozzle_contact_probe = true;
    for (const auto& line : prereq_lines(guided_run_steps(applicable_steps(in)))) {
        CHECK(line.prereq != kPrereqPaper);
    }
    in.nozzle_contact_probe = false;
    in.z_strategy = ZOffsetCalibrationStrategy::FIRMWARE_MANAGED;
    for (const auto& line : prereq_lines(guided_run_steps(applicable_steps(in)))) {
        CHECK(line.prereq != kPrereqPaper);
    }
}

TEST_CASE("a probe that sets the nozzle height starts the run unattended", "[calibration_run]") {
    CatalogInputs in = everything();
    in.nozzle_contact_probe = true;
    in.probe_sets_nozzle_height = true;
    const auto steps = guided_run_steps(applicable_steps(in));
    REQUIRE_FALSE(steps.empty());
    CHECK(steps.front().kind == StepKind::Heaters);
    for (const auto& s : steps) {
        CHECK(s.kind != StepKind::ZOffset);
        CHECK_FALSE(s.needs_hands);
    }
}

TEST_CASE_METHOD(RunFixture, "the run takes each step in turn, past a failure",
                 "[calibration_run]") {
    make_run(3);
    run->start();
    CHECK(run->phase() == RunPhase::Running);
    CHECK(fakes[0]->starts == 1);
    CHECK(fakes[1]->starts == 0);

    fakes[0]->finish("0.120 mm");
    CHECK(status_of(0) == StepStatus::Finished);
    CHECK(run->current() == 1);
    fakes[1]->fail("heater fault");
    CHECK(status_of(1) == StepStatus::Failed);
    CHECK(run->entries()[1].message == "heater fault");
    CHECK(fakes[2]->starts == 1);

    fakes[2]->finish("MZV 52 Hz");
    CHECK(run->phase() == RunPhase::Results);
    CHECK(run->finished_count() == 2);
    CHECK(run->can_save());
    CHECK(run->entries()[2].result.summary == "MZV 52 Hz");
}

TEST_CASE_METHOD(RunFixture, "a step that ends inside its own start moves the run on",
                 "[calibration_run]") {
    make_run(3);
    fakes[0]->immediate = StepOutcome::skipped();
    fakes[1]->immediate = StepOutcome::failed("no printer connection");
    run->start();
    CHECK(status_of(0) == StepStatus::Skipped);
    CHECK(status_of(1) == StepStatus::Failed);
    CHECK(status_of(2) == StepStatus::Running);
    CHECK(fakes[2]->starts == 1);
}

TEST_CASE_METHOD(RunFixture, "each step learns its place in the run and the run's step count",
                 "[calibration_run]") {
    make_run(3);
    run->start();
    fakes[0]->finish("0.120 mm");
    fakes[1]->finish("ok");
    for (int i = 0; i < 3; ++i) {
        INFO("step " << i);
        REQUIRE(fakes[static_cast<size_t>(i)]->ctx_ != nullptr);
        CHECK(fakes[static_cast<size_t>(i)]->ctx_->index == i);
        CHECK(fakes[static_cast<size_t>(i)]->ctx_->count == 3);
    }
}

TEST_CASE_METHOD(RunFixture, "stop aborts the running step and keeps what finished",
                 "[calibration_run]") {
    make_run(3);
    run->start();
    fakes[0]->finish("0.120 mm");
    run->stop();
    CHECK(fakes[1]->aborts == 1);
    CHECK(fakes[2]->starts == 0);
    CHECK(run->phase() == RunPhase::Results);
    CHECK(status_of(0) == StepStatus::Finished);
    CHECK(status_of(1) == StepStatus::Aborted);
    CHECK(status_of(2) == StepStatus::NotRun);
    CHECK_FALSE(run->results_lost());
    CHECK(run->can_save());
}

TEST_CASE_METHOD(RunFixture, "each step that ran reports its end once, a stopped one as aborted",
                 "[calibration_run][telemetry]") {
    make_run(4);
    std::vector<std::pair<std::string, StepStatus>> ends;
    std::string failure;
    std::string cause;
    run->set_step_end_sink([&](const CalibrationRun::StepEnd& end) {
        ends.emplace_back(end.info.id, end.status);
        // Timed from the step's own start, which a test runs in well under a minute.
        CHECK(end.duration_sec >= 0);
        CHECK(end.duration_sec < 60);
        if (end.status == StepStatus::Failed) {
            failure = std::string(end.message);
            cause = std::string(end.cause);
        }
    });
    run->start();
    fakes[0]->finish("0.120 mm");
    // The shown message is translated; the cause is the firmware's own words.
    fakes[1]->ctx_->done(StepOutcome::failed("Heizungsfehler", "ADC out of range"));
    run->stop();
    const std::vector<std::pair<std::string, StepStatus>> want = {
        {"a", StepStatus::Finished}, {"b", StepStatus::Failed}, {"c", StepStatus::Aborted}};
    // The step that never ran reports nothing, and the stopped step's own
    // Aborted report after the stop is not a second end.
    CHECK(ends == want);
    CHECK(failure == "Heizungsfehler");
    CHECK(cause == "ADC out of range");
}

TEST_CASE_METHOD(RunFixture, "a stop that restarts the firmware loses what finished",
                 "[calibration_run]") {
    make_run(2);
    fakes[1]->restarts_on_abort = true;
    run->start();
    fakes[0]->finish("0.120 mm");
    run->stop();
    CHECK(run->results_lost());
    CHECK_FALSE(run->can_save());

    FakeFinisher finisher;
    run->save_all(finisher);
    CHECK(finisher.saves == 0);
    // Klipper already dropped them; discarding needs no second restart.
    finisher.pending = false;
    run->discard_all(finisher);
    CHECK(finisher.discards == 0);
    CHECK(run->phase() == RunPhase::Discarded);
}

TEST_CASE_METHOD(RunFixture, "save all saves once and records the history only once it saved",
                 "[calibration_run]") {
    make_run(2);
    run->start();
    fakes[0]->finish("0.120 mm");
    fakes[1]->fail("timed out");

    FakeFinisher finisher;
    run->save_all(finisher);
    CHECK(finisher.saves == 1);
    CHECK(run->phase() == RunPhase::Saving);
    CHECK(finisher.recorded.empty());
    run->save_all(finisher);
    CHECK(finisher.saves == 1);

    finisher.saved();
    CHECK(run->phase() == RunPhase::Saved);
    CHECK(finisher.recorded == std::vector<std::string>{"a=0.120 mm"});
}

TEST_CASE_METHOD(RunFixture, "a failed save records nothing and can still be discarded",
                 "[calibration_run]") {
    make_run(1);
    run->start();
    fakes[0]->finish("0.120 mm");
    FakeFinisher finisher;
    run->save_all(finisher);
    finisher.failed("Klipper did not come back");
    CHECK(run->phase() == RunPhase::SaveFailed);
    CHECK(run->error() == "Klipper did not come back");
    CHECK(finisher.recorded.empty());

    run->discard_all(finisher);
    CHECK(finisher.discards == 1);
}

TEST_CASE_METHOD(RunFixture, "discard all restarts once and records nothing", "[calibration_run]") {
    make_run(2);
    run->start();
    fakes[0]->finish("0.120 mm");
    fakes[1]->finish("MZV 52 Hz");
    FakeFinisher finisher;
    run->discard_all(finisher);
    CHECK(finisher.discards == 1);
    CHECK(finisher.saves == 0);
    CHECK(run->phase() == RunPhase::Discarding);
    finisher.discarded();
    CHECK(run->phase() == RunPhase::Discarded);
    CHECK(finisher.recorded.empty());
}

TEST_CASE_METHOD(RunFixture, "a failed discard goes back to the choice with the reason",
                 "[calibration_run]") {
    make_run(1);
    run->start();
    fakes[0]->finish("0.120 mm");
    FakeFinisher finisher;
    run->discard_all(finisher);
    finisher.discard_failed("Klippy disconnected");
    CHECK(run->phase() == RunPhase::Results);
    CHECK(run->error() == "Klippy disconnected");
    CHECK(run->can_save());
}

TEST_CASE_METHOD(RunFixture, "discard all puts a firmware-persisted result back before restarting",
                 "[calibration_run]") {
    make_run(2);
    fakes[0]->restorable = true;
    run->start();
    fakes[0]->finish("Accepted at Z 1.235 mm");
    fakes[1]->finish("Nozzle PID");
    FakeFinisher finisher;
    run->discard_all(finisher);
    REQUIRE(fakes[0]->restores == 1);
    // The restart waits for the old offset to be back.
    CHECK(finisher.discards == 0);
    fakes[0]->restored("Restored to -1.245 mm");
    CHECK(run->entries()[0].restore_note == "Restored to -1.245 mm");
    CHECK(finisher.discards == 1);
    finisher.discarded();
    CHECK(run->phase() == RunPhase::Discarded);
    CHECK(finisher.recorded.empty());
}

TEST_CASE_METHOD(RunFixture, "a run whose only result was restored needs no restart",
                 "[calibration_run]") {
    make_run(1);
    fakes[0]->restorable = true;
    run->start();
    fakes[0]->finish("Accepted at Z 1.235 mm");
    FakeFinisher finisher;
    finisher.pending = false; // the firmware persisted it; Klipper holds nothing
    run->discard_all(finisher);
    fakes[0]->restored("Restored to -1.245 mm");
    CHECK(finisher.discards == 0);
    CHECK(run->phase() == RunPhase::Discarded);
}

TEST_CASE_METHOD(RunFixture,
                 "a result the firmware persisted can be discarded though none can be saved",
                 "[calibration_run]") {
    make_run(2);
    fakes[0]->restorable = true;
    run->start();
    CHECK_FALSE(run->can_discard());
    fakes[0]->finish("Accepted at Z 1.235 mm");
    fakes[1]->fail("heater fault");
    REQUIRE(run->phase() == RunPhase::Results);
    CHECK_FALSE(run->can_save());
    CHECK(run->can_discard());

    FakeFinisher finisher;
    finisher.pending = false;
    run->discard_all(finisher);
    CHECK(fakes[0]->restores == 1);
    fakes[0]->restored("Restored to -1.245 mm");
    CHECK(run->phase() == RunPhase::Discarded);
    CHECK_FALSE(run->can_discard());
}

TEST_CASE_METHOD(RunFixture, "a run with nothing kept offers no discard", "[calibration_run]") {
    make_run(1);
    run->start();
    fakes[0]->fail("heater fault");
    REQUIRE(run->phase() == RunPhase::Results);
    CHECK_FALSE(run->can_discard());
}

TEST_CASE("a firmware-managed Z offset is set, and restored, by one command",
          "[calibration_run][zoffset]") {
    const helix::PrinterDiscovery plain;
    CHECK(helix::zoffset::firmware_managed_offset_gcode(-1.245, plain, false, false) ==
          "SET_GCODE_OFFSET Z=-1.245");

    helix::PrinterDiscovery persisting;
    persisting.parse_objects(nlohmann::json::array({"gcode_macro SAVE_ZMOD_DATA"}));
    const std::string clear = helix::zoffset::stale_probe_delta_clear_gcode(persisting);
    REQUIRE_FALSE(clear.empty());
    CHECK(helix::zoffset::firmware_managed_offset_gcode(0.05, persisting, false, true) ==
          clear + "\nSET_GCODE_OFFSET Z=0.050");
    // Under a print the delta is live and stays.
    CHECK(helix::zoffset::firmware_managed_offset_gcode(0.05, persisting, true, true) ==
          "SET_GCODE_OFFSET Z=0.050");
}

TEST_CASE("a QIDI calibration result is stored by QIDI's own save while idle",
          "[calibration_run][zoffset][qidi][2234]") {
    helix::PrinterDiscovery qidi;
    qidi.parse_objects(nlohmann::json::array(
        {"save_variables", "gcode_macro save_zoffset", "gcode_macro set_zoffset"}));
    // QIDI's PRINT_START replaces the live offset with the stored one, so an
    // offset set while idle is kept only once the firmware's save stores it.
    CHECK(helix::zoffset::firmware_managed_offset_gcode(-0.09, qidi, false, true) ==
          "SET_GCODE_OFFSET Z=-0.090\nSAVE_ZOFFSET");
    // Under a print its PRINT_END stores the live offset.
    CHECK(helix::zoffset::firmware_managed_offset_gcode(-0.09, qidi, true, true) ==
          "SET_GCODE_OFFSET Z=-0.090");
    // Macros with QIDI's names on a printer that has reported no stored value
    // may have no store behind them: nothing is written there.
    CHECK(helix::zoffset::firmware_managed_offset_gcode(-0.09, qidi, false, false) ==
          "SET_GCODE_OFFSET Z=-0.090");
}

TEST_CASE("a guided run's results read as the measured values", "[calibration_run]") {
    CHECK(format_z_offset(-1.3) == "-1.300 mm");
    CHECK(format_pid(22.137, 1.0789, 113.4) == "22.1 / 1.08 / 113");
    CHECK(format_pid(68.2, 0.92, 1265.3) == "68.2 / 0.92 / 1265");
    CHECK(format_mpc(18.43) == "MPC 18.4 J/K");
    CHECK(join_shaper_axes(format_shaper_axis("mzv", 36.71), format_shaper_axis("ei", 47.6)) ==
          "X: MZV 36.7 · Y: EI 47.6");
    CHECK(join_shaper_axes(format_shaper_axis("mzv", 36.7), "") == "X: MZV 36.7");
    // The run's step list and results table: one axis per line; anything else unchanged.
    CHECK(shaper_axes_on_lines("X: 3HUMP_EI 83.2 · Y: MZV 39.6") ==
          "X: 3HUMP_EI 83.2\nY: MZV 39.6");
    CHECK(shaper_axes_on_lines("X: MZV 36.7") == "X: MZV 36.7");
    CHECK(shaper_axes_on_lines("nozzle PID · bed PID") == "nozzle PID · bed PID");
    CHECK(shaper_axes_on_lines("Failed: no accelerometer. Saves X: MZV 36.7") ==
          "Failed: no accelerometer. Saves X: MZV 36.7");
    CHECK(format_mesh_range(0.183) == "0.18 mm range");
}

TEST_CASE("a mesh's range is the spread of its stored points", "[calibration_run]") {
    const auto range = mesh_points_range(nlohmann::json{{0.1, -0.08}, {0.02, 0.05}});
    REQUIRE(range.has_value());
    CHECK(*range == Catch::Approx(0.18));
    CHECK_FALSE(mesh_points_range(nlohmann::json::array()).has_value());
    CHECK_FALSE(mesh_points_range(nlohmann::json()).has_value());
}

TEST_CASE("the Z offset a calibration staged is read from the pending config",
          "[calibration_run]") {
    using nlohmann::json;
    CHECK(staged_z_offset(json{{"probe", {{"z_offset", "-1.300"}}}}) == -1.3);
    CHECK(staged_z_offset(json{{"beacon model default", {{"model_offset", "0.120"}}}}) == 0.12);
    CHECK(staged_z_offset(json{{"stepper_z", {{"position_endstop", "0.5"}}}}) == 0.5);
    // A probe's own offset wins over an endstop, and nothing else is a Z offset.
    CHECK(staged_z_offset(json{{"stepper_z", {{"position_endstop", "0.5"}}},
                               {"probe", {{"z_offset", "-1.2"}}}}) == -1.2);
    CHECK_FALSE(staged_z_offset(json{{"bed_mesh default", {{"version", "1"}}}}).has_value());
    CHECK_FALSE(staged_z_offset(json::object()).has_value());
}

TEST_CASE_METHOD(RunFixture, "discard all restarts exactly when Klipper holds something",
                 "[calibration_run]") {
    make_run(2);
    run->start();
    fakes[0]->fail("bed heater fault");
    fakes[1]->fail("timed out");
    FakeFinisher finisher;
    // Nothing finished, but the failed step had staged part of its result.
    finisher.pending = true;
    run->discard_all(finisher);
    CHECK(finisher.pending_reads == 1);
    CHECK(finisher.discards == 1);

    make_run(1);
    run->start();
    fakes.back()->finish("Nozzle PID");
    FakeFinisher nothing_pending;
    nothing_pending.pending = false;
    run->discard_all(nothing_pending);
    CHECK(nothing_pending.discards == 0);
    CHECK(run->phase() == RunPhase::Discarded);
}

TEST_CASE_METHOD(RunFixture, "a failed step's staged part is saved and shown",
                 "[calibration_run]") {
    make_run(1);
    run->start();
    fakes[0]->ctx_->done(
        StepOutcome::failed_after("bed heater fault", {"Nozzle 22.1 / 1.08 / 113", {}}));
    CHECK(run->entries()[0].status == StepStatus::Failed);
    CHECK(run->entries()[0].result.summary == "Nozzle 22.1 / 1.08 / 113");
    CHECK(run->can_save());
    FakeFinisher finisher;
    run->save_all(finisher);
    finisher.saved();
    // Only a finished step goes into the history.
    CHECK(finisher.recorded.empty());
}

TEST_CASE_METHOD(RunFixture, "a restart from outside the run loses what it staged",
                 "[calibration_run]") {
    make_run(2);
    run->start();
    fakes[0]->finish("-1.300 mm");
    run->klippy_restarted();
    CHECK(run->results_lost());
    fakes[1]->fail("Klippy shutdown");
    CHECK(run->phase() == RunPhase::Results);
    CHECK_FALSE(run->can_save());
}

TEST_CASE_METHOD(RunFixture, "the restart Save all causes is the save's own", "[calibration_run]") {
    make_run(1);
    run->start();
    fakes[0]->finish("-1.300 mm");
    FakeFinisher finisher;
    run->save_all(finisher);
    run->klippy_restarted();
    CHECK_FALSE(run->results_lost());
    finisher.saved();
    CHECK(run->phase() == RunPhase::Saved);
    CHECK(finisher.recorded == std::vector<std::string>{"a=-1.300 mm"});
}

TEST_CASE_METHOD(RunFixture, "stop says it restarts exactly when the running step's abort does",
                 "[calibration_run]") {
    using Effect = CalibrationRun::StopEffect;
    make_run(3);
    run->start();
    CHECK(run->stop_effect() == Effect::EndsStep);
    fakes[0]->restarts_on_abort = true;
    CHECK(run->stop_effect() == Effect::Restarts);
    fakes[0]->finish("0.120 mm");
    CHECK(run->stop_effect() == Effect::EndsStep);
    fakes[1]->restarts_on_abort = true;
    CHECK(run->stop_effect() == Effect::RestartDropsResults);
    run->stop();
    CHECK(run->results_lost());
    CHECK(run->stop_effect() == Effect::EndsStep);
}

TEST_CASE_METHOD(RunFixture, "after a failed step the run waits for the printer to be idle",
                 "[calibration_run]") {
    make_run(3);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    run->set_busy_watch(std::move(watch));
    run->start();
    fakes[0]->finish("0.120 mm");
    REQUIRE(fakes[1]->starts == 1);

    // Its command outlived the wait and still holds the printer.
    busy->printer_busy = true;
    fakes[1]->fail("PID_CALIBRATE printer still busy after extended wait");
    CHECK(status_of(1) == StepStatus::Failed);
    CHECK(fakes[2]->starts == 0);
    CHECK(run->phase() == RunPhase::Running);
    CHECK(run->waiting_on() == 1);
    CHECK(run->current() == -1);

    busy->go_idle();
    CHECK(fakes[2]->starts == 1);
    CHECK(run->waiting_on() == -1);
    CHECK(run->current() == 2);
}

TEST_CASE_METHOD(RunFixture, "a step that fails on an idle printer goes straight on",
                 "[calibration_run]") {
    make_run(2);
    run->set_busy_watch(std::make_unique<FakeBusyWatch>());
    run->start();
    fakes[0]->fail("heater fault");
    CHECK(fakes[1]->starts == 1);
    CHECK(run->waiting_on() == -1);
}

TEST_CASE_METHOD(RunFixture, "stopping while the printer finishes a failed step aborts nothing",
                 "[calibration_run]") {
    make_run(2);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    busy->printer_busy = true;
    run->set_busy_watch(std::move(watch));
    run->start();
    // The nozzle was tuned before the bed's calibration outlived the wait.
    fakes[0]->ctx_->done(
        StepOutcome::failed_after("printer still busy", {"Nozzle 22 / 1 / 100", {}}));
    REQUIRE(run->waiting_on() == 0);
    CHECK(run->stop_effect() == CalibrationRun::StopEffect::PrinterFinishes);

    run->stop();
    CHECK(run->phase() == RunPhase::Results);
    CHECK(status_of(0) == StepStatus::Failed);
    CHECK(status_of(1) == StepStatus::NotRun);
    CHECK(fakes[0]->aborts == 0);
    // A SAVE_CONFIG would queue behind the command still running.
    CHECK(run->printer_finishing());
    CHECK_FALSE(run->can_save());
    CHECK_FALSE(run->can_discard());

    busy->go_idle();
    CHECK_FALSE(run->printer_finishing());
    CHECK(run->can_save());
    CHECK(fakes[1]->starts == 0);
}

TEST_CASE_METHOD(RunFixture, "a Klipper restart during the wait ends the run instead of going on",
                 "[calibration_run]") {
    make_run(2);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    busy->printer_busy = true;
    run->set_busy_watch(std::move(watch));
    run->start();
    fakes[0]->fail("Heater heater_bed not heating at expected rate");
    REQUIRE(run->waiting_on() == 0);

    run->klippy_restarted();
    CHECK(run->phase() == RunPhase::Results);
    CHECK(run->end_note() == CalibrationRun::EndNote::KlipperStopped);
    CHECK(status_of(1) == StepStatus::NotRun);
    CHECK_FALSE(run->printer_finishing());

    // The restarted Klipper reports idle: nothing may start after a heater fault.
    busy->go_idle();
    CHECK(fakes[1]->starts == 0);
}

TEST_CASE_METHOD(RunFixture, "a wait past its ceiling ends the run and keeps Save shut",
                 "[calibration_run]") {
    make_run(2);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    busy->printer_busy = true;
    run->set_busy_watch(std::move(watch));
    run->start();
    fakes[0]->ctx_->done(
        StepOutcome::failed_after("printer still busy", {"Nozzle 22 / 1 / 100", {}}));
    REQUIRE(run->waiting_on() == 0);
    CHECK(busy->ceiling_ms == wait_ceiling_ms(fakes[0]->info()));

    busy->time_out();
    CHECK(run->phase() == RunPhase::Results);
    CHECK(run->end_note() == CalibrationRun::EndNote::PrinterStayedBusy);
    CHECK(fakes[1]->starts == 0);
    CHECK_FALSE(run->can_save());
}

TEST_CASE("the wait's ceiling follows the step's priced time", "[calibration_run]") {
    StepInfo heaters = step(StepKind::Heaters, "heaters");
    heaters.minutes = 67;
    CHECK(wait_ceiling_ms(heaters) == (2u * 67u + 30u) * 60000u);
    heaters.minutes = 0;
    CHECK(wait_ceiling_ms(heaters) == 30u * 60000u);
}

TEST_CASE_METHOD(RunFixture,
                 "a result the left-running command staged turns the failure into a finish",
                 "[calibration_run]") {
    make_run(2);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    busy->printer_busy = true;
    run->set_busy_watch(std::move(watch));
    run->start();
    fakes[0]->late = StepOutcome::finished({"Nozzle 22 / 1 / 100 · Bed 14.9 / 0.4 / 140", {}});
    fakes[0]->fail("printer still busy");
    REQUIRE(status_of(0) == StepStatus::Failed);

    busy->go_idle();
    CHECK(status_of(0) == StepStatus::Finished);
    CHECK(run->entries()[0].result.summary == "Nozzle 22 / 1 / 100 · Bed 14.9 / 0.4 / 140");
    CHECK(fakes[1]->starts == 1);
}

TEST_CASE_METHOD(RunFixture,
                 "a failed step the run waits on reports its end once the wait settles it",
                 "[calibration_run][telemetry]") {
    make_run(2);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    busy->printer_busy = true;
    run->set_busy_watch(std::move(watch));
    std::vector<StepStatus> ends;
    run->set_step_end_sink([&](const CalibrationRun::StepEnd& end) { ends.push_back(end.status); });
    run->start();
    fakes[0]->late = StepOutcome::finished({"Nozzle 22 / 1 / 100", {}});
    fakes[0]->fail("printer still busy");
    CHECK(ends.empty());
    SECTION("the printer goes idle") {
        busy->go_idle();
        REQUIRE(ends.size() == 1);
        CHECK(ends[0] == StepStatus::Finished);
    }
    // Every other way the wait ends reports the failure, once.
    SECTION("the wait passes its ceiling") {
        busy->time_out();
        CHECK(ends == std::vector<StepStatus>{StepStatus::Failed});
    }
    SECTION("Klipper restarts during the wait") {
        run->klippy_restarted();
        CHECK(ends == std::vector<StepStatus>{StepStatus::Failed});
    }
    SECTION("the user stops the run during the wait") {
        run->stop();
        CHECK(ends == std::vector<StepStatus>{StepStatus::Failed});
    }
}

TEST_CASE("the PID gains Klipper staged are read from the pending config", "[calibration_run]") {
    const nlohmann::json pending = {
        {"heater_bed",
         {{"control", "pid"}, {"pid_kp", "14.888"}, {"pid_ki", "0.462"}, {"pid_kd", "119.9"}}},
        {"extruder", {{"pid_Kp", 22.1}, {"pid_Ki", 1.08}, {"pid_Kd", 113.0}}}};
    const auto bed = staged_pid(pending, "heater_bed");
    REQUIRE(bed);
    CHECK(bed->kp == Catch::Approx(14.888));
    CHECK(bed->kd == Catch::Approx(119.9));
    const auto nozzle = staged_pid(pending, "extruder");
    REQUIRE(nozzle);
    CHECK(nozzle->ki == Catch::Approx(1.08));
    CHECK_FALSE(staged_pid(pending, "heater_chamber"));
    CHECK_FALSE(staged_pid({{"heater_bed", {{"control", "pid"}}}}, "heater_bed"));
}

TEST_CASE_METHOD(RunFixture, "the screen wakes when the run ends, a step fails or needs the owner",
                 "[calibration_run]") {
    make_run(3);
    fakes[2]->info_.needs_hands = true;
    RunSighting before = sight(*run);
    const auto wakes = [&]() {
        const RunSighting now = sight(*run);
        const bool w = calls_for_owner(before, now);
        before = now;
        return w;
    };
    run->start();
    CHECK_FALSE(wakes()); // an automatic step starting
    fakes[0]->ctx_->progress({"cycle 3", 40, {}});
    CHECK_FALSE(wakes());
    fakes[0]->fail("heater fault");
    // The failure and the next step's start land together; the failure wakes.
    CHECK(wakes());
    fakes[1]->finish("ok");
    CHECK(wakes()); // the third step needs the owner
    fakes[2]->finish("0.1 mm");
    CHECK(wakes()); // the steps ended
}

TEST_CASE("the heater step is priced from each heater's heating and cycles", "[calibration_run]") {
    // A 350 mm bed under Kalico's TOLERANCE: 2 s/°C, about six cycles of 6 min.
    HeaterPricing nozzle{46.0f, 0.25f, false, false, true};
    HeaterPricing bed{70.0f, 2.0f, true, false, true};
    CHECK(heaters_step_minutes({nozzle, bed}) == 41);
    // The same bed on mainline Klipper's five fixed cycles.
    nozzle.tolerance = false;
    bed.tolerance = false;
    CHECK(heaters_step_minutes({nozzle, bed}) == 35);
    // A smaller, quicker bed takes less.
    bed.climb_rate = 1.0f;
    bed.heat_seconds = 35.0f;
    CHECK(heaters_step_minutes({nozzle, bed}) == 19);
    // MPC heats, then measures for a fixed stretch.
    CHECK(heaters_step_minutes({HeaterPricing{40.0f, 0.25f, false, true, false}}) == 5);
    CHECK(heaters_step_minutes({}) == 0);
}

TEST_CASE_METHOD(RunFixture, "a Klipper shutdown under a running step ends the run when it reports",
                 "[calibration_run]") {
    make_run(3);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    run->set_busy_watch(std::move(watch));
    run->start();
    // A heater fault shuts Klipper down mid-calibration; the shutdown zeroes
    // the busy flag, so no wait starts.
    run->klippy_restarted();
    REQUIRE(run->phase() == RunPhase::Running);
    fakes[0]->fail("Heater heater_bed not heating at expected rate");
    CHECK(run->phase() == RunPhase::Results);
    CHECK(run->end_note() == CalibrationRun::EndNote::KlipperStopped);
    CHECK(status_of(1) == StepStatus::NotRun);
    CHECK(status_of(2) == StepStatus::NotRun);
    // Klipper back at READY changes nothing.
    busy->go_idle();
    CHECK(fakes[1]->starts == 0);
    CHECK(fakes[2]->starts == 0);
}

TEST_CASE_METHOD(RunFixture, "a wait past its ceiling opens Save again once the printer is idle",
                 "[calibration_run]") {
    make_run(2);
    auto watch = std::make_unique<FakeBusyWatch>();
    FakeBusyWatch* busy = watch.get();
    busy->printer_busy = true;
    run->set_busy_watch(std::move(watch));
    run->start();
    fakes[0]->ctx_->done(
        StepOutcome::failed_after("printer still busy", {"Nozzle 22 / 1 / 100", {}}));
    busy->time_out();
    REQUIRE(run->phase() == RunPhase::Results);
    CHECK_FALSE(run->can_save());

    busy->go_idle();
    CHECK_FALSE(run->printer_finishing());
    CHECK(run->can_save());
    CHECK(fakes[1]->starts == 0);
}

TEST_CASE("a late recheck takes only gains this calibration staged", "[calibration_run]") {
    const nlohmann::json earlier = {
        {"heater_bed", {{"pid_kp", "70.1"}, {"pid_ki", "1.1"}, {"pid_kd", "1190.0"}}}};
    const nlohmann::json same = earlier;
    const nlohmann::json fresh = {
        {"heater_bed", {{"pid_kp", "14.888"}, {"pid_ki", "0.462"}, {"pid_kd", "119.9"}}}};
    CHECK_FALSE(newly_staged_pid(earlier, same, "heater_bed"));
    const auto got = newly_staged_pid(earlier, fresh, "heater_bed");
    REQUIRE(got);
    CHECK(got->kp == Catch::Approx(14.888));
    CHECK(newly_staged_pid(nlohmann::json(), fresh, "heater_bed"));
    CHECK_FALSE(newly_staged_pid(nlohmann::json(), fresh, "extruder"));
}
