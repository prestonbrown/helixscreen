// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_pa_calibration.cpp
 * @brief helix::pacal provider table + PACalibrateCollector
 *
 * Two things are worth pinning here.
 *
 * The capability gate: stock Klipper cannot measure pressure advance, so a
 * printer that does not advertise a measuring firmware's command must report
 * the capability ABSENT rather than offer a screen that can only fail. That is
 * the difference between a hidden button and a refusal the user cannot act on.
 *
 * The collector contract: the console result line - not the RPC reply - is the
 * authority for completion, exactly as for PID_CALIBRATE. A run that outlives
 * its RPC timeout is still running.
 */

#include "../../include/flashforge_pa_sweep.h"
#include "../../include/moonraker_advanced_api.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/pa_calibration.h"
#include "../../include/pa_calibration_run.h"
#include "../../include/printer_discovery.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "mock/moonraker_client_mock_impl.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <regex>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A discovery populated the way Moonraker's object list would populate it.
PrinterDiscovery with_objects(const std::vector<std::string>& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.set_printer_objects(objects);
    return hw;
}

/// A Snapmaker U1 as its object list reports it: the flow calibrator has no
/// status object, filament_parameters (which it depends on) does.
PrinterDiscovery u1() {
    return with_objects({"extruder", "filament_parameters"});
}

} // namespace

TEST_CASE("a nozzle force sensor makes measuring something the plugin can add",
          "[pa_calibration]") {
    for (const char* sensor : {"prtouch_v3", "load_cell", "load_cell_probe"}) {
        INFO(sensor);
        CHECK(pacal::can_add_measuring(with_objects({"extruder", sensor})));
    }
    CHECK_FALSE(pacal::can_add_measuring(with_objects({"extruder", "probe", "bltouch"})));
    // Still addable once the companion runs, so its switch stays reachable.
    CHECK(pacal::can_add_measuring(with_objects({"extruder", "prtouch_v3", "helix_pa_gauge"})));
}

TEST_CASE("Each firmware's console lines read as progress, result or failure", "[pa_calibration]") {
    const PrinterDiscovery flow = u1();
    const PrinterDiscovery ff = with_objects({"extruder", "ff_pa"});
    const PrinterDiscovery gauge = with_objects({"extruder", "helix_pa_gauge"});
    struct Row {
        const PrinterDiscovery& hw;
        const char* line;
        const char* result;  // captured value; "" = must not match; nullptr = not checked
        const char* attempt; // captured value; nullptr = not checked
        int fails;           // 1, 0, or -1 = not checked
    };
    // U1 lines are flow_calibrator.py's format strings, gauge lines helix_pa_gauge.py's.
    const Row rows[] = {
        {flow, "measure k: 0.02000", "", "0.02000", -1},
        {flow, "Got pressure advance: 0.0412", "0.0412", nullptr, 0},
        {flow, "pressure_advance: 0.041200", "", nullptr, -1}, // a SET_PRESSURE_ADVANCE echo
        {flow, "flow k is out of range, use default value:0.02", nullptr, nullptr, 1},
        {flow, "abort calibration: filament runout", nullptr, nullptr, 1},
        // Every candidate the sweep tries echoes this ':' shape; only the '=' line is final.
        {ff, "// pressure_advance: 0.010000", "", "0.010000", -1},
        {ff,
         "// ff_pa: T0 pressure_advance = 0.021667   (mean of 3 sweep winners:"
         " 0.0200, 0.0250, 0.0200)",
         "0.021667", nullptr, -1},
        {gauge, "HELIX_PA: step 3/7", "", "3", -1},
        {gauge, "HELIX_PA: measured K=0.0812 (signal/noise 14, 112 steps)", "0.0812", nullptr, 0},
        {gauge, "HELIX_PA: measured K=0.0812 (saved for PLA|white)", "0.0812", nullptr, -1},
        {gauge, "pressure_advance: 0.140000", "", nullptr, -1},
        {gauge, "HELIX_PA: no result: signal/noise 0.0 < 8", nullptr, nullptr, 1},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        const auto proc = pacal::procedure_for(row.hw, 0, 220).value();
        const std::string line = row.line;
        std::smatch m;
        if (row.result) {
            const bool found = std::regex_search(line, m, std::regex(proc.result_pattern));
            CHECK((found ? m[1].str() : std::string()) == row.result);
        }
        if (row.attempt) {
            REQUIRE(std::regex_search(line, m, std::regex(proc.attempt_pattern)));
            CHECK(m[1].str() == row.attempt);
        }
        if (row.fails >= 0) {
            CHECK(std::regex_search(line, std::regex(proc.failure_pattern)) == (row.fails == 1));
        }
    }
}

TEST_CASE("PA plausibility band brackets what each measurement can produce", "[pa_calibration]") {
    const auto range = pacal::sane_range(u1());
    REQUIRE(range.low < range.high);
    REQUIRE(range.extruder_kind != nullptr);
    // A direct-drive result sits inside; a Bowden-scale number does not.
    REQUIRE(pacal::is_plausible(u1(), 0.0412f));
    REQUIRE_FALSE(pacal::is_plausible(u1(), 0.6f));
    REQUIRE_FALSE(pacal::is_plausible(u1(), 0.0f));

    // The force gauge sweep tests 0.02..0.14.
    const auto band = pacal::sane_range(with_objects({"extruder", "helix_pa_gauge"}));
    REQUIRE(band.low == Catch::Approx(0.02f));
    REQUIRE(band.high == Catch::Approx(0.14f));
}

class PACalibrateTestFixture : public LVGLTestFixture {
  public:
    PACalibrateTestFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        // execute_gcode()'s halted gate would otherwise reject every command.
        state_.set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);

        hw_ = u1();
    }
    ~PACalibrateTestFixture() {
        run_.reset();
        api_.reset();
    }

    /// Through pacal::start_run, as the calibration panel starts it.
    void start() {
        pacal::RunCallbacks cb;
        cb.on_result = [this](float k) {
            captured_k_ = k;
            result_received_.store(true);
        };
        cb.on_error = [this](const std::string& message) {
            captured_error_ = message;
            error_received_.store(true);
        };
        cb.on_attempt = [this](const pacal::Attempt& a) {
            attempts_.push_back(a.index);
            expected_ = a.expected;
            last_k_so_far_ = a.k_tried;
        };
        run_ = pacal::start_run(*api_, mock_client_, hw_, {0, 245, "extruder"}, std::move(cb));
        REQUIRE(run_);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    void say(const std::string& line) {
        mock_client_.dispatch_gcode_response(line);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
    PrinterDiscovery hw_;
    std::shared_ptr<pacal::Run> run_;

    std::atomic<bool> result_received_{false};
    std::atomic<bool> error_received_{false};
    float captured_k_ = 0.0f;
    std::string captured_error_;
    std::vector<int> attempts_;
    int expected_ = 0;
    float last_k_so_far_ = 0.0f;
};

TEST_CASE_METHOD(PACalibrateTestFixture, "PA collector counts probes and completes exactly once",
                 "[pa_collector]") {
    start();
    say("// measure k: 0.02000");
    say("// measure area: 0.01810");
    say("// measure k: 0.06000");
    say("// measure k: 0.04000");
    REQUIRE(attempts_.size() == 3);
    REQUIRE(attempts_.back() == 3);
    REQUIRE(last_k_so_far_ == Catch::Approx(0.04f));
    REQUIRE(expected_ > 0);
    // Only a line Klipper marks as an error ends the run.
    say("// measure area: fitting error 0.00120");
    REQUIRE_FALSE(error_received_.load());
    REQUIRE_FALSE(result_received_.load());

    say("// Got pressure advance: 0.0412");
    REQUIRE(result_received_.load());
    REQUIRE_FALSE(error_received_.load());

    // A second result or a late error must not fire again.
    result_received_.store(false);
    say("// Got pressure advance: 0.0999");
    say("!! Something went wrong afterwards");
    REQUIRE_FALSE(result_received_.load());
    REQUIRE_FALSE(error_received_.load());
    REQUIRE(captured_k_ == Catch::Approx(0.0412f).margin(0.00001f));
}

TEST_CASE_METHOD(PACalibrateTestFixture, "PA collector ends on a failure and says why",
                 "[pa_collector]") {
    struct Row {
        const char* line;
        const char* shown;
        const char* also;
    };
    // The firmware's own sentence reaches the screen untrimmed, and a missing command names
    // itself: that calls for something else from the user than a run gone wrong.
    const Row row = GENERATE(values<Row>({
        {"!! Unknown command:\"FLOW_CALIBRATE\"", "FLOW_CALIBRATE", ""},
        {"// flow k is out of range, use default value:0.02", "out of range", ""},
        {"!! Extruder reported no filament at the sensor after 40 mm of priming. The calibration"
         " was cancelled before any extrusion and the nozzle is cooling down.",
         "no filament at the sensor", "nozzle is cooling down"},
    }));
    CAPTURE(row.line);
    start();
    say(row.line);
    REQUIRE(error_received_.load());
    REQUIRE_FALSE(result_received_.load());
    CHECK(captured_error_.find(row.shown) != std::string::npos);
    CHECK(captured_error_.find(row.also) != std::string::npos);
}

TEST_CASE_METHOD(PACalibrateTestFixture, "PA collector is silent after it is cancelled",
                 "[pa_collector]") {
    start();
    run_->stop();

    // The firmware finishes the run it is in; its result is no longer news.
    say("// Got pressure advance: 0.0412");
    say("!! late failure");

    REQUIRE_FALSE(result_received_.load());
    REQUIRE_FALSE(error_received_.load());
}

// Stock FlashForge eBoard sweep

namespace {

/// A stock or Z-Mod Creator 5: [pa_adjust] in the config, the two latch pins
/// on the object list.
PrinterDiscovery stock_creator5(std::vector<std::string> extra = {}) {
    std::vector<std::string> objects = {"extruder", "output_pin enable_pin_tmc_x",
                                        "output_pin enable_pin_tmc_y"};
    objects.insert(objects.end(), extra.begin(), extra.end());
    PrinterDiscovery hw = with_objects(objects);
    hw.parse_config_keys(nlohmann::json{{"pa_adjust", nlohmann::json::object()}});
    return hw;
}

} // namespace

TEST_CASE("Printer objects decide whether, how and by whom PA is measured", "[pa_calibration]") {
    const auto pa_adjust = [](PrinterDiscovery hw) {
        hw.parse_config_keys(nlohmann::json{{"pa_adjust", nlohmann::json::object()}});
        return hw;
    };
    // FF_PA_CALIBRATE comes from the [ff_pa] extra: an object, never a gcode_macro.
    PrinterDiscovery ff = with_objects({"extruder", "toolchanger"});
    ff.set_printer_objects({"extruder", "toolchanger", "ff_pa"});
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        bool supported, per_tool;
        std::optional<pacal::Kept> kept;
        bool firmware_runs;
        int tool, temp;
        const char* command; // "" = no single command to send
        std::optional<bool> applies;
    };
    using Kept = pacal::Kept;
    const Row rows[] = {
        // Heaters, a probe and a tool offset macro measure nothing.
        {"no measuring firmware",
         with_objects({"extruder", "heater_bed", "probe", "toolchanger",
                       "gcode_macro CALIBRATE_TOOL_OFFSETS"}),
         false, false, std::nullopt, false, 0, 245, "", std::nullopt},
        // SM_PRINT_FLOW_CALIBRATE says nothing outside a print, so FLOW_CALIBRATE is sent.
        {"Snapmaker U1", u1(), true, true, Kept::Permanently, true, 2, 245,
         "FLOW_CALIBRATE TEMP=245", true},
        {"ff_pa object", ff, true, true, std::nullopt, true, 2, 245, "FF_PA_CALIBRATE TOOL=2",
         false},
        // It installs with SET_PRESSURE_ADVANCE, which lasts until Klipper restarts.
        {"nozzle force gauge", with_objects({"extruder", "prtouch_v3", "helix_pa_gauge"}), true,
         false, Kept::ThisSession, true, 0, 220, "HELIX_PA_CALIBRATE TEMP=220", std::nullopt},
        // The stock sweep is driven step by step.
        {"stock FlashForge sweep", stock_creator5(), true, true, Kept::ThisSession, false, 0, 220,
         "", std::nullopt},
        {"Klipper4FlashForge beats the stock sweep", stock_creator5({"ff_pa"}), true, true,
         Kept::Nothing, true, 1, 220, "FF_PA_CALIBRATE TOOL=1", false},
        {"[pa_adjust] without the latch pins", pa_adjust(with_objects({"extruder"})), false, false,
         std::nullopt, false, 0, 220, "", std::nullopt},
        {"latch pins without [pa_adjust]",
         with_objects({"extruder", "output_pin enable_pin_tmc_x", "output_pin enable_pin_tmc_y"}),
         false, false, std::nullopt, false, 0, 220, "", std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(pacal::is_supported(row.hw) == row.supported);
        CHECK(pacal::provider_name(row.hw).empty() != row.supported);
        if (row.supported) {
            CHECK(pacal::is_per_tool(row.hw) == row.per_tool);
            const auto traits = pacal::traits(row.hw);
            REQUIRE(traits.has_value());
            CHECK(traits->firmware_runs_procedure == row.firmware_runs);
            if (row.kept) {
                CHECK(traits->kept == *row.kept);
            }
        }
        const auto p = pacal::procedure_for(row.hw, row.tool, row.temp);
        REQUIRE(p.has_value() == (*row.command != '\0'));
        if (p) {
            const std::string command = row.command;
            CHECK(p->start_gcode == command);
            CHECK(p->command_word == command.substr(0, command.find(' ')));
            if (row.applies) {
                CHECK(p->applies_result == *row.applies);
            }
        }
    }
}

class PaSweepRunFixture : public LVGLTestFixture {
  public:
    PaSweepRunFixture() : mock_client_(MoonrakerClientMock::PrinterType::FLASHFORGE_CREATOR5_ZMOD) {
        state_.init_subjects(false);
        state_.set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
        hw_ = stock_creator5();
        mock_client_.impl().set_pa_verdicts({0, 9, 0, 9, 0, 0, 0}); // 0.020 wins every sweep
    }
    ~PaSweepRunFixture() override {
        run_.reset();
        api_.reset();
    }

    void start(uint32_t verdict_deadline_ms = 5000) {
        pacal::RunCallbacks cb;
        cb.on_result = [this](float k) {
            k_ = k;
            done_.store(true);
        };
        cb.on_error = [this](const std::string& m) {
            error_ = m;
            done_.store(true);
        };
        cb.on_attempt = [this](const pacal::Attempt& a) {
            attempts_.push_back(a);
            if (at_attempt_ && static_cast<int>(attempts_.size()) == at_attempt_n_) {
                at_attempt_();
            }
        };
        run_ = pacal::start_run(*api_, mock_client_, hw_, {0, 220, "extruder", verdict_deadline_ms},
                                std::move(cb));
        REQUIRE(run_);
    }

    std::vector<std::string> scripts() const {
        return mock_client_.gcode_script_history();
    }

    bool sent(const std::string& needle) const {
        for (const auto& s : scripts()) {
            if (s.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    float pin(const char* object) const {
        return mock_client_.impl().pa_latch_pin_status(object).value("value", -1.f);
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
    PrinterDiscovery hw_;
    std::shared_ptr<pacal::Run> run_;
    std::atomic<bool> done_{false};
    /// Runs inside the Nth attempt callback, as a tap on Stop mid-run would.
    std::function<void()> at_attempt_;
    int at_attempt_n_ = 0;
    float k_ = 0.f;
    std::string error_;
    std::vector<pacal::Attempt> attempts_;
};

TEST_CASE_METHOD(PaSweepRunFixture, "PA sweep run measures, restores and applies the result",
                 "[pa_sweep]") {
    nlohmann::json midway;
    at_attempt_n_ = 2;
    at_attempt_ = [this, &midway]() {
        midway = mock_client_.mock_db_get(helix::flashforge::pa_sweep::kSavedStateNamespace,
                                          helix::flashforge::pa_sweep::kSavedStateKey);
    };
    start();
    REQUIRE(wait_until([this]() { return done_.load(); }, 20000));
    INFO("error: " << error_);
    CHECK(error_.empty());
    // Mid-run the printer holds the sweep's values; the record holds the ones before it, and
    // is dropped once the restore comes back clean.
    REQUIRE(midway.is_object());
    CHECK(midway.value("extruder", "") == "extruder");
    CHECK(midway.value("max_accel", 0.f) == 10000.f);
    CHECK(midway.value("square_corner_velocity", 0.f) == 5.f);
    CHECK(mock_client_
              .mock_db_get(helix::flashforge::pa_sweep::kSavedStateNamespace,
                           helix::flashforge::pa_sweep::kSavedStateKey)
              .is_null());
    CHECK(k_ == Catch::Approx(0.020f));
    // Three sweeps of seven lines, each judged.
    REQUIRE(attempts_.size() == 21);
    CHECK(attempts_[1].verdict == pacal::Verdict::Pass);
    CHECK(attempts_[0].verdict == pacal::Verdict::Fail);
    CHECK(attempts_[2].k_tried == Catch::Approx(0.015f));
    // The latch is released and the result installed for the session.
    CHECK(pin("output_pin enable_pin_tmc_x") == 0.f);
    CHECK(pin("output_pin enable_pin_tmc_y") == 0.f);
    CHECK(sent("SET_KINEMATIC_POSITION X="));
    CHECK(scripts().back() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.020000");
}

TEST_CASE_METHOD(PaSweepRunFixture, "PA sweep run stopped mid-sweep restores and reports nothing",
                 "[pa_sweep]") {
    at_attempt_n_ = 3;
    at_attempt_ = [this]() { run_->stop(); };
    start();
    REQUIRE(wait_until([this]() { return sent("RESTORE_GCODE_STATE NAME=helix_pa_sweep"); }));
    process_lvgl(200);
    CHECK_FALSE(done_.load());
    CHECK(attempts_.size() == 3);
    CHECK(pin("output_pin enable_pin_tmc_x") == 0.f);
    CHECK(pin("output_pin enable_pin_tmc_y") == 0.f);
    CHECK_FALSE(sent("SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.020000"));
}

TEST_CASE_METHOD(PaSweepRunFixture, "PA sweep run keeps the record when its restore fails",
                 "[pa_sweep]") {
    at_attempt_n_ = 1;
    at_attempt_ = [this]() {
        mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT, "lost",
                                            "RESTORE_GCODE_STATE");
    };
    start();
    REQUIRE(wait_until([this]() { return done_.load(); }, 20000));
    CHECK(mock_client_
              .mock_db_get(helix::flashforge::pa_sweep::kSavedStateNamespace,
                           helix::flashforge::pa_sweep::kSavedStateKey)
              .is_object());
}

TEST_CASE_METHOD(PaSweepRunFixture, "PA sweep connect check drops a record when the latch is clear",
                 "[pa_sweep]") {
    mock_client_.mock_db_set(helix::flashforge::pa_sweep::kSavedStateNamespace,
                             helix::flashforge::pa_sweep::kSavedStateKey,
                             helix::flashforge::pa_sweep::saved_run_state_to_json(
                                 {"extruder", {true, 20000.f, 7.f, 0.02f, 0.04f, 2.f}}));
    helix::flashforge::pa_sweep::check_interrupted_run(
        [this]() -> IMoonrakerAPI* { return api_.get(); }, []() {});
    REQUIRE(wait_until(
        [this]() {
            helix::ui::UpdateQueue::instance().drain();
            return !mock_client_
                        .mock_db_get(helix::flashforge::pa_sweep::kSavedStateNamespace,
                                     helix::flashforge::pa_sweep::kSavedStateKey)
                        .is_object();
        },
        5000));
}

TEST_CASE_METHOD(PaSweepRunFixture, "PA sweep run sends the restore at once on disconnect",
                 "[pa_sweep]") {
    float latched_at_disconnect = -1.f;
    at_attempt_n_ = 2;
    at_attempt_ = [this, &latched_at_disconnect]() {
        latched_at_disconnect = pin("output_pin enable_pin_tmc_x");
        run_->before_disconnect();
    };
    start();
    REQUIRE(wait_until(
        [this]() { return !attempts_.empty() && pin("output_pin enable_pin_tmc_y") == 0.f; }));
    CHECK(latched_at_disconnect == 1.f);
    CHECK(sent("SET_VELOCITY_LIMIT ACCEL=10000 SQUARE_CORNER_VELOCITY=5"));
    process_lvgl(200);
    CHECK_FALSE(done_.load());
    CHECK(attempts_.size() == 2);
}

TEST_CASE_METHOD(PaSweepRunFixture,
                 "PA sweep run that loses its link before starting sends nothing", "[pa_sweep]") {
    start();
    run_->before_disconnect(); // before the snapshot query has even gone out
    process_lvgl(300);
    CHECK_FALSE(done_.load());
    CHECK_FALSE(sent("G28"));
    CHECK_FALSE(sent("SAVE_GCODE_STATE"));
}

TEST_CASE_METHOD(PaSweepRunFixture, "PA sweep run ends when a line never gets a verdict",
                 "[pa_sweep]") {
    mock_client_.impl().set_pa_verdicts({0, -1}); // the second line's PA_GET is never answered
    start(150);
    REQUIRE(wait_until([this]() { return done_.load(); }, 15000));
    INFO("error: " << error_);
    CHECK(error_.find("did not report a verdict") != std::string::npos);
    CHECK(attempts_.size() == 1);
    CHECK(pin("output_pin enable_pin_tmc_x") == 0.f);
    CHECK(sent("RESTORE_GCODE_STATE NAME=helix_pa_sweep"));
}

TEST_CASE_METHOD(PaSweepRunFixture, "PA sweep run refuses to start and sends nothing",
                 "[pa_sweep]") {
    enum class Why { RecordUnwritable, ToolNotMounted, LatchAlreadySet };
    const Why why = GENERATE(Why::RecordUnwritable, Why::ToolNotMounted, Why::LatchAlreadySet);
    CAPTURE(static_cast<int>(why));
    const char* shown = "";
    if (why == Why::RecordUnwritable) {
        mock_client_.fail_next("server.database.post_item");
    } else if (why == Why::ToolNotMounted) {
        mock_client_.impl().set_zmod_active_tool(2); // T2 on the carriage, T0 asked for
        shown = "T0 is not mounted";
    } else {
        mock_client_.gcode_script("SET_PIN PIN=enable_pin_tmc_x VALUE=1.00");
        mock_client_.clear_gcode_script_history();
        shown = "still switched off";
    }
    start();
    REQUIRE(wait_until([this]() { return done_.load(); }));
    INFO("error: " << error_);
    CHECK_FALSE(error_.empty());
    CHECK(error_.find(shown) != std::string::npos);
    CHECK_FALSE(sent("G28"));
    CHECK_FALSE(sent("SAVE_GCODE_STATE"));
    CHECK(pin("output_pin enable_pin_tmc_x") == (why == Why::LatchAlreadySet ? 1.f : 0.f));
}
