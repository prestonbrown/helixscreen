// SPDX-License-Identifier: GPL-3.0-or-later

// The load cell calibration: what it reads off the console, what it writes, and when it stops.

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "load_cell_klipper.h"
#include "load_cell_runner.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/mock_client_subclass.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;
using helix::load_cell::Problem;
using helix::load_cell::Stage;
using helix::load_cell::klipper::KlipperSession;

namespace {

const std::string kTareLine = "// Load cell tare value: -1.00% (-334759)";
const std::string kCalibrationLine =
    "// Calibration value: -1.41% (-473078), Counts/gram: 108.06172,             Total "
    "capacity: +/- 307.41Kg";
const std::string kOnePercent = "ERROR: Tare and Calibration readings are less than 1% different!";

/// A session with the bed tared, waiting for the weight.
KlipperSession at_weight(bool single_tare, const std::string& after_tare = "") {
    KlipperSession f;
    f.set_single_tare_config(single_tare);
    f.begin();
    REQUIRE(f.bed_is_empty().command == "LOAD_CELL_CALIBRATE");
    REQUIRE(f.command_done(true, "").command == "TARE");
    f.line(kTareLine);
    f.line(after_tare);
    f.command_done(true, "");
    REQUIRE(f.stage() == Stage::Place);
    return f;
}

std::string reading(double per_gram) {
    std::string line = kCalibrationLine;
    line.replace(line.find("108.06172"), 9, std::to_string(per_gram));
    return line;
}

/// Records what is sent and never answers.
class SilentApi : public MoonrakerAPIMock {
  public:
    SilentApi(MoonrakerClientMock& client, PrinterState& state) : MoonrakerAPIMock(client, state) {
        hardware_.set_printer_objects({"load_cell_probe"});
    }
    const PrinterDiscovery& hardware() const override {
        return hardware_;
    }
    void execute_gcode(const std::string& gcode, SuccessCallback ok, ErrorCallback, uint32_t, bool,
                       SuccessCallback, bool, bool) override {
        sent.push_back(gcode);
        done = std::move(ok);
    }
    void register_method_callback(const std::string&, const std::string&,
                                  helix::SharedCallback<void(const nlohmann::json&)> cb) override {
        notify = std::move(cb);
    }
    /// Klipper prints @p line, if any, and finishes the last command.
    void answer(const std::string& line = "") {
        if (!line.empty()) {
            notify({{"params", nlohmann::json::array({line})}});
        }
        done();
        UpdateQueue::instance().drain_until_empty();
    }
    SuccessCallback done;
    helix::SharedCallback<void(const nlohmann::json&)> notify;
    std::vector<std::string> sent;

  private:
    PrinterDiscovery hardware_;
};

class LoadCellFixture : public LVGLTestFixture {
  public:
    LoadCellFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        state.set_printer_connection_state(2, "Connected");
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<SilentApi>(client, state);
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());
        UpdateQueue::instance().drain_until_empty();
        runner = std::make_unique<LoadCellRunner>(state);
        runner->init_subjects();
    }
    ~LoadCellFixture() override {
        runner.reset();
        set_moonraker_api(previous_api_);
        UpdateQueue::instance().drain_until_empty();
        client.disconnect();
        api.reset();
    }

    helix::testing::ShutdownFirst<helix::testing::MockClientSubclass> client;
    PrinterState state;
    std::unique_ptr<SilentApi> api;
    std::unique_ptr<LoadCellRunner> runner;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

TEST_CASE("load cell: reads Klipper's two answers and nothing else", "[load_cell_cal]") {
    const auto tare = load_cell::klipper::parse_tare_reply(kTareLine);
    REQUIRE(tare);
    CHECK(tare->percent == Catch::Approx(-1.00));
    CHECK(tare->counts == -334759);
    const auto kalico =
        load_cell::klipper::parse_tare_reply("// Load cell tare value: 0 = -1.00% (-334759)");
    REQUIRE(kalico);
    CHECK(kalico->counts == -334759);
    const auto cal = load_cell::klipper::parse_calibration_reply(kCalibrationLine);
    REQUIRE(cal);
    CHECK(cal->percent == Catch::Approx(-1.41));
    CHECK(cal->counts_per_gram == Catch::Approx(108.06172));

    CHECK_FALSE(load_cell::klipper::parse_tare_reply("// Load cell tare value: -1.00% -334759"));
    CHECK_FALSE(load_cell::klipper::parse_tare_reply(kTareLine + " x"));
    std::string changed = kCalibrationLine;
    changed.replace(changed.find("Counts/gram"), 11, "Counts/kilo");
    CHECK_FALSE(load_cell::klipper::parse_calibration_reply(changed));
}

TEST_CASE("load cell: a 1% refusal writes the values only where one tare number fits",
          "[load_cell_cal]") {
    SECTION("one number") {
        KlipperSession f = at_weight(true);
        REQUIRE(f.weigh(1280).command == "CALIBRATE GRAMS=1280");
        f.line(kCalibrationLine);
        // A second reading of the same weight before anything is kept.
        REQUIRE(f.command_done(false, kOnePercent).command == "CALIBRATE GRAMS=1280");
        f.line(kCalibrationLine);
        f.command_done(false, kOnePercent);
        REQUIRE(f.stage() == Stage::Result);
        const auto save = f.save();
        CHECK(save.cancel == "ABORT");
        CHECK(save.command.empty());
        REQUIRE(save.write);
        CHECK(save.write->section == "load_cell_probe");
        using Values = std::vector<std::pair<std::string, std::string>>;
        CHECK(save.write->values ==
              Values{{"counts_per_gram", "108.06172"}, {"reference_tare_counts", "-334759"}});
    }
    SECTION("no weight on the bed") {
        KlipperSession f = at_weight(true);
        f.weigh(1280);
        f.line("// Calibration value: -1.01% (-337900), Counts/gram: 2.45391,             Total "
               "capacity: +/- 13522.99Kg");
        CHECK(f.command_done(false, kOnePercent).command.empty());
        CHECK(f.stage() == Stage::Place);
        CHECK(f.problem() == Problem::Unchanged);
        CHECK_FALSE(f.save().write);
    }
    SECTION("several channels, none in the config yet") {
        KlipperSession f = at_weight(true, "// Channel 0: -0.50% (-167379)");
        f.weigh(1280);
        f.line(kCalibrationLine);
        f.command_done(false, kOnePercent);
        CHECK(f.problem() == Problem::TooLight);
        CHECK_FALSE(f.save().write);
    }
    SECTION("a list") {
        CHECK_FALSE(load_cell::klipper::holds_single_tare(nlohmann::json::array({1, 2, 3, 4})));
        KlipperSession f = at_weight(false);
        f.weigh(1280);
        f.line(kCalibrationLine);
        CHECK(f.command_done(false, kOnePercent).command.empty());
        CHECK(f.stage() == Stage::Place);
        CHECK(f.problem() == Problem::TooLight);
        // 1280 g moved the reading 0.41%.
        CHECK(f.needed_grams() == 3200);
        CHECK_FALSE(f.save().write);
    }
}

TEST_CASE("load cell: two readings more than 2% apart never save", "[load_cell_cal]") {
    KlipperSession f = at_weight(true);
    f.weigh(1280);
    f.line(reading(108.0));
    f.command_done(false, kOnePercent);
    f.line(reading(110.5));
    f.command_done(false, kOnePercent);
    CHECK(f.stage() == Stage::Place);
    CHECK(f.problem() == Problem::ReadingMoved);
    CHECK_FALSE(f.save().write);
}

TEST_CASE_METHOD(LoadCellFixture, "load cell run: leaving closes the printer's session",
                 "[load_cell_cal]") {
    REQUIRE(runner->start() == LoadCellRefusal::Ok);
    runner->bed_is_empty();
    REQUIRE(api->sent == std::vector<std::string>{"LOAD_CELL_CALIBRATE"});
    runner->leave();
    CHECK(api->sent == std::vector<std::string>{"LOAD_CELL_CALIBRATE", "ABORT"});

    // Leaving while ACCEPT is in flight leaves the save to finish.
    KlipperSession f = at_weight(false);
    f.weigh(1280);
    f.line(kCalibrationLine);
    f.command_done(true, "");
    REQUIRE(f.save().command == "ACCEPT");
    CHECK(f.leave().cancel.empty());
    CHECK(f.command_done(true, "").save_config);
}

TEST_CASE_METHOD(LoadCellFixture, "load cell run: a print refuses the start", "[load_cell_cal]") {
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    UpdateQueue::instance().drain_until_empty();
    CHECK(runner->start() == LoadCellRefusal::JobHoldsMachine);
    runner->bed_is_empty();
    CHECK(api->sent.empty());
}

TEST_CASE_METHOD(LoadCellFixture, "load cell run: a print that starts during ACCEPT is not lost",
                 "[load_cell_cal]") {
    REQUIRE(runner->start() == LoadCellRefusal::Ok);
    runner->bed_is_empty();
    api->answer();
    api->answer(kTareLine);
    runner->weigh(1280);
    api->answer(kCalibrationLine);
    runner->save();
    REQUIRE(api->sent.back() == "ACCEPT");

    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    UpdateQueue::instance().drain_until_empty();
    api->answer();
    const auto stage = [] {
        return static_cast<Stage>(
            lv_subject_get_int(lv_xml_get_subject(nullptr, "load_cell_stage")));
    };
    CHECK(stage() == Stage::Result);

    // The result outlives the print, and saves without a second ACCEPT.
    for (const char* job : {"paused", "printing", "complete"}) {
        state.update_from_status({{"print_stats", {{"state", job}}}});
        UpdateQueue::instance().drain_until_empty();
        CHECK(stage() == Stage::Result);
    }
    CHECK(api->sent.back() == "ACCEPT");
    runner->save();
    CHECK(api->sent.back() == "SAVE_CONFIG");
}
