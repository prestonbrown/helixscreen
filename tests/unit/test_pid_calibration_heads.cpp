// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Which heater the heater calibration tunes on a printer with several heads
// (prestonbrown/helixscreen#1870).

#include "ui_panel_calibration_pid.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/firmware_supervised_override.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/pid_calibration_panel_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/operation_timeout_guard.h"
#include "core/update_queue.h"
#include "moonraker_advanced_api.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tool_state.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using Access = helix::ui::PIDCalibrationPanelTestAccess;

namespace {

void load_tools(const nlohmann::json& objects) {
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    auto& ts = helix::ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    ts.init_tools(hw);
}

/// A filament system that refuses to heat the nozzle.
class NozzleBlockedMock : public helix::AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    std::string nozzle_heat_blocked_reason() const override {
        return "Load a tool before heating the nozzle";
    }
};

/// Serves one stored calibration history to CalibrationHistory::load().
class StoredHistoryAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void database_get_item(const std::string&, const std::string&,
                           helix::SharedCallback<void(const nlohmann::json&)> on_success,
                           ErrorCallback) override {
        on_success(stored);
    }
    nlohmann::json stored;
};

struct PidHeadsFixture : LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    PIDCalibrationPanel panel;

    /// The calibration collectors watch the process-wide Klipper state, which cases restore.
    helix::KlippyState global_klippy_before_ = helix::KlippyState::SHUTDOWN;

    PidHeadsFixture() {
        get_printer_state().init_subjects(false);
        global_klippy_before_ = static_cast<helix::KlippyState>(
            lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()));
        panel.init_subjects();
        panel.set_api(&api);
    }
    ~PidHeadsFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
        set_global_klippy(global_klippy_before_);
    }

    static void set_global_klippy(helix::KlippyState klippy) {
        get_printer_state().set_klippy_state_sync(klippy);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// An MPC run whose RPC times out keeps its collector listening behind a long backstop;
    /// the user aborts it and starts a second run. Returns the first run's backstop.
    OperationTimeoutGuard* abort_timed_out_run_and_restart();

    /// Brings due whatever idle-fallback backstop is armed now, read through its guard.
    void fire_armed_backstop() {
        OperationTimeoutGuard* armed = helix::calibration::armed_idle_backstop();
        lv_timer_t* timer = armed ? armed->pending_timer() : nullptr;
        if (timer) {
            lv_timer_set_period(timer, 1);
            lv_timer_ready(timer);
        }
        process_lvgl(20);
        for (int i = 0; i < 4; ++i)
            helix::ui::UpdateQueue::instance().drain();
    }

    void toolchanger(int active_tool) {
        load_tools(nlohmann::json::array(
            {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "heater_bed"}));
        helix::ToolState::instance().update_from_status(
            {{"toolchanger", {{"tool_number", active_tool}}}});
    }

    void set_active_tool(int tool) {
        helix::ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", tool}}}});
        helix::ui::UpdateQueue::instance().drain();
    }

    static int subject_int(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    void start() {
        client.clear_gcode_script_history();
        Access::start_clicked(panel);
        helix::ui::UpdateQueue::instance().drain();
    }

    bool sent(const std::string& needle) const {
        const auto& h = client.gcode_script_history();
        return std::any_of(h.begin(), h.end(), [&](const std::string& line) {
            return line.find(needle) != std::string::npos;
        });
    }
};

} // namespace

TEST_CASE_METHOD(PidHeadsFixture, "Calibration tunes the heater the panel targets",
                 "[pid][pid_heads]") {
    const char* expected = nullptr;
    SECTION("a tool changer's active tool") {
        toolchanger(1);
        Access::activate(panel);
        expected = "PID_CALIBRATE HEATER=extruder1 ";
    }
    SECTION("the head the user picks") {
        toolchanger(1);
        Access::activate(panel);
        Access::head_clicked(panel, 0);
        expected = "PID_CALIBRATE HEATER=extruder ";
    }
    SECTION("a single-extruder printer's extruder") {
        load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
        Access::activate(panel);
        expected = "PID_CALIBRATE HEATER=extruder ";
    }
    SECTION("the bed, picked on a tool changer") {
        toolchanger(1);
        Access::activate(panel);
        Access::bed_clicked(panel);
        expected = "PID_CALIBRATE HEATER=heater_bed ";
    }
    SECTION("MPC on the active tool") {
        toolchanger(1);
        Access::activate(panel);
        Access::use_mpc(panel);
        expected = "MPC_CALIBRATE HEATER=extruder1 ";
    }
    start();
    CHECK(sent(expected));
    // One heater per run: the other head is never named too.
    CHECK(sent("HEATER=extruder ") ==
          (std::string(expected).find("extruder ") != std::string::npos));
}

TEST_CASE_METHOD(PidHeadsFixture, "The part fan runs only for the head holding the active tool",
                 "[pid][pid_heads]") {
    toolchanger(1);
    Access::activate(panel);

    SECTION("active head: the fan is set") {
        Access::set_fan_speed(panel, 50);
        start();
        CHECK(sent("M106"));
    }
    SECTION("parked head: M106 would cool the active tool, so none is sent") {
        Access::head_clicked(panel, 0);
        Access::set_fan_speed(panel, 50);
        start();
        CHECK(sent("PID_CALIBRATE HEATER=extruder "));
        CHECK_FALSE(sent("M106"));
    }
}

TEST_CASE_METHOD(PidHeadsFixture, "MPC migration names the fan that cools the picked head",
                 "[pid][pid_heads][mpc_migration]") {
    auto cooling_fan = [&]() -> std::string {
        for (const auto& e : Access::mpc_migration_edits(panel)) {
            if (e.key == "cooling_fan" && e.type == helix::system::ConfigEdit::Type::ADD_IF_ABSENT)
                return e.value;
        }
        return "";
    };

    SECTION("single extruder: Klipper's [fan]") {
        load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
        helix::writable_hardware(api).parse_objects(
            nlohmann::json::array({"extruder", "heater_bed", "fan"}));
        Access::activate(panel);
        CHECK(cooling_fan() == "fan");
    }
    SECTION("single extruder with no [fan]: no cooling_fan to name") {
        load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
        helix::writable_hardware(api).parse_objects(
            nlohmann::json::array({"extruder", "heater_bed", "fan_generic part"}));
        Access::activate(panel);
        CHECK(cooling_fan().empty());
    }
    SECTION("tool changer: the active head's own fan") {
        helix::writable_hardware(api).parse_objects(
            nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1",
                                   "heater_bed", "fan_generic T1_partfan"}));
        toolchanger(1);
        helix::ToolState::instance().update_from_status(
            {{"tool T1", {{"fan", "fan_generic T1_partfan"}}}});
        Access::activate(panel);
        CHECK(cooling_fan() == "fan_generic T1_partfan");

        Access::head_clicked(panel, 0); // parked: no part fan reaches it
        CHECK(cooling_fan().empty());
    }
    SECTION("tool changer naming its fan_generic by bare name: the fan object") {
        // klipper-toolchanger takes `fan: T1_partfan` for [fan_generic T1_partfan]
        // and reports the name as written; Kalico's cooling_fan needs the object.
        helix::writable_hardware(api).parse_objects(
            nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1",
                                   "heater_bed", "fan_generic T1_partfan"}));
        toolchanger(1);
        helix::ToolState::instance().update_from_status({{"tool T1", {{"fan", "T1_partfan"}}}});
        Access::activate(panel);
        CHECK(cooling_fan() == "fan_generic T1_partfan");
    }
    SECTION("the bed has no cooling fan") {
        load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
        Access::activate(panel);
        Access::bed_clicked(panel);
        CHECK(cooling_fan().empty());
    }
}

TEST_CASE_METHOD(PidHeadsFixture, "An MPC heater with no cooling_fan is offered the part fan",
                 "[pid][pid_heads][mpc_migration]") {
    struct KalicoScope {
        KalicoScope() {
            setenv("HELIX_MOCK_KALICO", "1", 1);
        }
        ~KalicoScope() {
            get_printer_state().set_hardware(helix::PrinterDiscovery{});
            unsetenv("HELIX_MOCK_KALICO");
        }
    } kalico_scope;
    helix::PrinterDiscovery kalico;
    kalico.set_is_kalico(true);
    get_printer_state().set_hardware(kalico);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    helix::writable_hardware(api).parse_objects(
        nlohmann::json::array({"extruder", "heater_bed", "fan"}));

    auto activate_and_detect = [&]() {
        Access::activate(panel);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        helix::ui::UpdateQueue::instance().drain();
    };

    SECTION("taking the offer stops at the confirmation, before any calibration") {
        activate_and_detect();
        REQUIRE(subject_int("cal_offer_cooling_fan") == 1);
        lv_subject_set_int(lv_xml_get_subject(nullptr, "cal_add_cooling_fan"), 1);
        start();
        CHECK_FALSE(sent("MPC_CALIBRATE"));
    }
    SECTION("declining calibrates with no config change") {
        activate_and_detect();
        REQUIRE(subject_int("cal_offer_cooling_fan") == 1);
        start();
        CHECK(sent("MPC_CALIBRATE HEATER=extruder "));
    }
    SECTION("supervising firmware gets no offer, since the offer rewrites the config") {
        helix::test::FirmwareSupervisedFor on(true);
        activate_and_detect();
        CHECK(subject_int("cal_offer_cooling_fan") == 0);
        start();
        CHECK(sent("MPC_CALIBRATE HEATER=extruder "));
    }
    SECTION("a heater that names a fan gets no offer") {
        client.set_extruder_cooling_fan("fan_generic mine");
        activate_and_detect();
        CHECK(subject_int("cal_offer_cooling_fan") == 0);
    }
    SECTION("a PID nozzle moving to MPC stops at the switch page, which runs it") {
        client.set_extruder_control("pid");
        activate_and_detect();
        REQUIRE(subject_int("cal_needs_migration") == 1);
        start();
        CHECK(subject_int("pid_page") == 1);
        CHECK_FALSE(sent("MPC_CALIBRATE"));
        // Switch and calibrate waits for a heater power.
        CHECK(subject_int("cal_switch_ready") == 0);
        Access::power_pick(panel, 3);
        CHECK(subject_int("cal_switch_ready") == 1);
        // The part fan rides along with the rewrite unless switched off.
        CHECK(subject_int("cal_add_cooling_fan") == 1);
        lv_subject_set_int(lv_xml_get_subject(nullptr, "cal_add_cooling_fan"), 0);
        bool names_fan = false;
        for (const auto& e : Access::mpc_migration_edits(panel)) {
            names_fan = names_fan || e.key == "cooling_fan";
        }
        CHECK_FALSE(names_fan);
    }
    SECTION("the intro's time and the switch page's agree through the part-fan toggle") {
        client.set_extruder_control("pid");
        activate_and_detect();
        auto text = [](const char* name) {
            lv_subject_t* s = lv_xml_get_subject(nullptr, name);
            REQUIRE(s != nullptr);
            return std::string(lv_subject_get_string(s));
        };
        // The minutes in a line: the number after "about".
        auto minutes = [](const std::string& line) {
            const auto at = line.find_first_of("0123456789", line.find("about"));
            REQUIRE(at != std::string::npos);
            return std::stoi(line.substr(at));
        };
        const int before = minutes(text("pid_duration_text"));
        Access::measure_fan_row_clicked(panel);
        const int footer = minutes(text("pid_duration_text"));
        REQUIRE(footer != before);
        start();
        REQUIRE(subject_int("pid_page") == 1);
        CHECK(minutes(text("cal_switch_run_text")) == footer);
    }
    SECTION("a filament system that blocks the nozzle after the switch page opened stops it") {
        client.set_extruder_control("pid");
        activate_and_detect();
        start();
        Access::power_pick(panel, 3);
        REQUIRE(subject_int("cal_switch_ready") == 1);
        helix::test::RegisteredBackend<NozzleBlockedMock> blocked(4);
        REQUIRE_FALSE(helix::AmsState::instance().nozzle_heat_blocked_reason().empty());

        Access::switch_mpc_clicked(panel);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::IDLE);
        CHECK(subject_int("pid_page") == 1);
        CHECK_FALSE(sent("MPC_CALIBRATE"));
    }
    SECTION("leaving the offer behind drops the choice") {
        activate_and_detect();
        lv_subject_set_int(lv_xml_get_subject(nullptr, "cal_add_cooling_fan"), 1);
        Access::bed_clicked(panel);
        CHECK(subject_int("cal_offer_cooling_fan") == 0);
        CHECK(subject_int("cal_add_cooling_fan") == 0);
    }
}

TEST_CASE_METHOD(PidHeadsFixture, "The tool chips mark the active tool's head",
                 "[pid][pid_heads]") {
    toolchanger(1);
    Access::activate(panel);
    CHECK(subject_int("pid_cal_multi_tool") == 1);
    CHECK(subject_int("pid_cal_tool_count") == 2);
    CHECK(subject_int("pid_cal_tool_selected_0") == 0);
    CHECK(subject_int("pid_cal_tool_selected_1") == 1);
    CHECK(lv_xml_get_event_cb(nullptr, "on_pid_cal_tool") != nullptr);
}

TEST_CASE_METHOD(PidHeadsFixture,
                 "A run's part fan is turned off whatever tool is active by then, and only if set",
                 "[pid][pid_heads]") {
    toolchanger(1);
    Access::activate(panel);
    bool fan_set = true;
    SECTION("the run set the active head's fan") {
        Access::set_fan_speed(panel, 50);
        start();
        REQUIRE(sent("M106"));
        set_active_tool(0);
    }
    SECTION("a parked head's run never set it") {
        Access::head_clicked(panel, 0);
        Access::set_fan_speed(panel, 50);
        start();
        fan_set = false;
    }
    client.clear_gcode_script_history();
    Access::turn_off_fan(panel);
    CHECK(sent("M107") == fan_set);
}

TEST_CASE_METHOD(PidHeadsFixture, "A closed panel stops following the active tool",
                 "[pid][pid_heads]") {
    toolchanger(1);
    Access::activate(panel);
    REQUIRE(subject_int("cal_show_pid_fan") == 1);

    panel.cleanup();
    set_active_tool(0);
    CHECK(subject_int("cal_show_pid_fan") == 1);
}

TEST_CASE_METHOD(PidHeadsFixture, "An open panel hides the fan when its tool is parked",
                 "[pid][pid_heads]") {
    toolchanger(1);
    Access::activate(panel);
    set_active_tool(0);
    CHECK(subject_int("cal_show_pid_fan") == 0);
}

// Klipper runs one command at a time, so a running print owns the heaters and
// the fan. A pause accepts commands, so a calibration's own fan still goes off.
TEST_CASE_METHOD(PidHeadsFixture, "Leaving a calibrating panel stops only what no print owns",
                 "[pid][pid_heads]") {
    using helix::PrintJobState;
    const auto [job, heaters_off, fan_off] = GENERATE(table<PrintJobState, bool, bool>({
        {PrintJobState::STANDBY, true, true},
        {PrintJobState::PRINTING, false, false},
        {PrintJobState::PAUSED, false, true},
    }));
    get_printer_state().init_subjects(false);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    Access::activate(panel);
    Access::set_fan_speed(panel, 50);
    start();
    REQUIRE(sent("M106"));

    helix::test::set_wire_state(get_printer_state(), job);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()) ==
            (job != PrintJobState::STANDBY));
    client.clear_gcode_script_history();
    panel.on_deactivating(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(sent("TURN_OFF_HEATERS") == heaters_off);
    CHECK(sent("M107") == fan_off);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
}

TEST_CASE_METHOD(PidHeadsFixture, "A heating calibration shows the E-stop until it ends",
                 "[pid][calibration_holds]") {
    get_printer_state().init_subjects(false);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    Access::activate(panel);
    REQUIRE_FALSE(Access::holds_machine_busy(panel));
    start();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
    CHECK(Access::holds_machine_busy(panel));

    // Walking away aborts the run and drops the hold with it.
    panel.on_deactivating(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(Access::holds_machine_busy(panel));
}

TEST_CASE_METHOD(PidHeadsFixture, "A finished calibration waits for the user's choice",
                 "[pid][calibration_result]") {
    get_printer_state().init_subjects(false);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    Access::activate(panel);
    start();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
    client.clear_gcode_script_history();
    const int restarts = client.call_count("printer.restart");

    // PID_CALIBRATE stages its gains for the next SAVE_CONFIG.
    helix::MoonrakerClientMockTestAccess::stage_config_change(client, "extruder", "pid_kp",
                                                              "25.000");
    panel.on_calibration_result(true, 25.0f, 1.5f, 110.0f);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::REVIEW);
    // Before is the gain printer.cfg runs today (the mock's 22.865), not the staged one.
    auto text = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return std::string(lv_subject_get_string(s));
    };
    CHECK(text("pid_result_before_0") == "22.865");
    CHECK(text("pid_result_after_0") == "25.000");
    // Nothing is written until the user says so.
    CHECK_FALSE(sent("SAVE_CONFIG"));
    CHECK(subject_int("pid_result_in_run_2") == 1);
    CHECK(subject_int("pid_result_in_run_3") == 0);

    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    SECTION("Save to Config writes it") {
        Access::result_save(panel);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(sent("SAVE_CONFIG"));
        // The record waits for the restart that confirms the save.
        CHECK(history.entry("heaters") == nullptr);
        set_global_klippy(helix::KlippyState::STARTUP);
        set_global_klippy(helix::KlippyState::READY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(history.entry("heaters") != nullptr);
    }
    SECTION("Keep for Now sends nothing") {
        // The bed was tuned in an earlier run; tuning the nozzle must not erase it.
        history.record(api, "heaters", "Bed Kp 1",
                       nlohmann::json{{"heater_bed", {{"control", "pid"}, {"kp", 1.0}}}});
        Access::result_keep(panel);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(history.entry("heaters") != nullptr);
        const auto& kept = history.entry("heaters")->values;
        CHECK(kept.contains("heater_bed"));
        REQUIRE(kept.contains("extruder"));
        CHECK(kept["extruder"]["kp"].get<double>() == Catch::Approx(25.0));
        CHECK_FALSE(kept["extruder"]["date"].get<std::string>().empty());
        CHECK_FALSE(sent("SAVE_CONFIG"));
        CHECK(client.call_count("printer.restart") == restarts);
        CHECK(panel.get_state() == PIDCalibrationPanel::State::IDLE);
    }
    SECTION("Keep for Now after an old-format record keeps each heater's own date and name") {
        // Written before heaters kept their own date and summary: one date, no summaries.
        StoredHistoryAPI stored_api{client, state};
        helix::calibration::History old;
        old["heaters"] = {
            "2026-03-04", "Nozzle Kp 1, Bed Kp 2",
            nlohmann::json{
                {"extruder", {{"control", "pid"}, {"kp", 1.0}, {"ki", 0.5}, {"kd", 9.0}}},
                {"heater_bed", {{"control", "pid"}, {"kp", 2.0}, {"ki", 0.25}, {"kd", 8.0}}}}};
        stored_api.stored = helix::calibration::history_to_json(old);
        history.load(stored_api);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(history.entry("heaters") != nullptr);
        REQUIRE(history.entry("heaters")->date == "2026-03-04");

        Access::result_keep(panel);
        helix::ui::UpdateQueue::instance().drain_until_empty();

        const auto* kept = history.entry("heaters");
        REQUIRE(kept != nullptr);
        // The heater that was not tuned keeps the date the whole record had.
        CHECK(kept->values["heater_bed"]["date"] == "2026-03-04");
        CHECK(kept->values["extruder"]["date"] != "2026-03-04");
        CHECK(kept->values["heater_bed"]["summary"].get<std::string>().rfind("Bed", 0) == 0);
        // The joined summary names both heaters.
        CHECK(kept->summary.find("Nozzle") != std::string::npos);
        CHECK(kept->summary.find("Bed") != std::string::npos);
        // The cards show each heater's own date.
        const std::string bed = text("pid_bed_today");
        const std::string nozzle = text("pid_nozzle_today");
        CHECK(bed.find("Mar 4") != std::string::npos);
        CHECK(nozzle.find("Mar 4") == std::string::npos);
    }
    SECTION("Discard restarts Klipper to drop the staged result") {
        Access::result_discard(panel);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK_FALSE(sent("SAVE_CONFIG"));
        CHECK(client.call_count("printer.restart") == restarts + 1);
        CHECK(panel.get_state() == PIDCalibrationPanel::State::IDLE);
        CHECK(history.entry("heaters") == nullptr);
    }
    history.clear();
}

TEST_CASE_METHOD(PidHeadsFixture, "A run that switched the heater's control saves at once",
                 "[pid][calibration_result][mpc_migration]") {
    // printer.cfg already names the new control, untuned until this result is
    // saved: no page offers a way to leave it unsaved.
    get_printer_state().init_subjects(false);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    Access::activate(panel);
    Access::start_mpc_migration(panel);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    Access::begin_pid_run(panel);
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
    client.clear_gcode_script_history();

    SECTION("the result is staged: it is saved") {
        helix::MoonrakerClientMockTestAccess::stage_config_change(client, "extruder",
                                                                  "block_heat_capacity", "17.9");
        panel.on_calibration_result(true, 24.0f, 1.3f, 108.0f);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(sent("SAVE_CONFIG"));
        CHECK(panel.get_state() != PIDCalibrationPanel::State::REVIEW);
    }
    SECTION("the result is gone: it says so, and saves nothing") {
        panel.on_calibration_result(true, 24.0f, 1.3f, 108.0f);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK_FALSE(sent("SAVE_CONFIG"));
        CHECK(panel.get_state() == PIDCalibrationPanel::State::ERROR);
    }
}

TEST_CASE_METHOD(PidHeadsFixture, "Save on a result a restart dropped says so instead of saving",
                 "[pid][calibration_result]") {
    get_printer_state().init_subjects(false);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    Access::activate(panel);
    start();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
    helix::MoonrakerClientMockTestAccess::stage_config_change(client, "extruder", "pid_kp",
                                                              "25.000");
    panel.on_calibration_result(true, 25.0f, 1.5f, 110.0f);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::REVIEW);

    // Klipper restarted for another reason while the page was up.
    helix::MoonrakerClientMockTestAccess::drop_pending_config(client);
    client.clear_gcode_script_history();
    Access::result_save(panel);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(sent("SAVE_CONFIG"));
    CHECK(panel.get_state() == PIDCalibrationPanel::State::ERROR);
}

TEST_CASE_METHOD(PidHeadsFixture, "A result page will not restart Klipper under a print",
                 "[pid][calibration_result]") {
    get_printer_state().init_subjects(false);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    Access::activate(panel);
    start();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
    helix::MoonrakerClientMockTestAccess::stage_config_change(client, "extruder", "pid_kp",
                                                              "22.865");
    panel.on_calibration_result(true, 22.865f, 1.292f, 101.178f);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::REVIEW);

    // A print started from another client while the page was open.
    lv_subject_t* blocked = get_printer_state().print_state().get_machine_motion_blocked_subject();
    lv_subject_set_int(blocked, 1);
    client.clear_gcode_script_history();
    const int restarts = client.call_count("printer.restart");
    Access::result_save(panel);
    Access::result_discard(panel);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(sent("SAVE_CONFIG"));
    CHECK(client.call_count("printer.restart") == restarts);
    CHECK(panel.get_state() == PIDCalibrationPanel::State::REVIEW);
    lv_subject_set_int(blocked, 0);
}

TEST_CASE_METHOD(PidHeadsFixture, "Supervising firmware still offers Save to Config",
                 "[pid][calibration_result][firmware_supervised]") {
    // #2154 refuses HelixScreen's own file writes; Klipper's SAVE_CONFIG is allowed there.
    helix::test::FirmwareSupervisedFor on(true);
    get_printer_state().init_subjects(false);
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
    Access::activate(panel);
    start();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
    helix::MoonrakerClientMockTestAccess::stage_config_change(client, "extruder", "pid_kp",
                                                              "22.865");
    panel.on_calibration_result(true, 22.865f, 1.292f, 101.178f);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(panel.get_state() == PIDCalibrationPanel::State::REVIEW);
    CHECK(subject_int("pid_result_hide_save") == 0);
}

namespace {
std::string progress_text() {
    lv_subject_t* s = lv_xml_get_subject(nullptr, "pid_progress_text");
    REQUIRE(s != nullptr);
    return lv_subject_get_string(s);
}
void discover_extruder() {
    get_printer_state().init_subjects(false);
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed"}));
    get_printer_state().set_hardware(hw);
    get_printer_state().temperature_state().init_extruders(hw.heaters());
    load_tools(nlohmann::json::array({"extruder", "heater_bed"}));
}
void nozzle_at(double c) {
    get_printer_state().update_from_status({{"extruder", {{"temperature", c}}}});
    helix::ui::UpdateQueue::instance().drain();
}
} // namespace

// The screensaver suspends the panel mid-run; the printer keeps calibrating,
// so on waking the progress has to follow the heater again.
TEST_CASE_METHOD(PidHeadsFixture, "A calibration's progress follows the heater after a wake",
                 "[pid][pid_progress]") {
    discover_extruder();
    panel.on_activate();
    start();
    nozzle_at(100.0);
    REQUIRE(progress_text().find("100") != std::string::npos);

    panel.on_deactivate(DeactivateReason::Suspended);
    nozzle_at(140.0);
    panel.on_activate();
    nozzle_at(160.0);
    CHECK(progress_text().find("160") != std::string::npos);
}

// MPC_CALIBRATE narrates its own phases; the PID heat-up wording must not
// replace them on every temperature report.
TEST_CASE_METHOD(PidHeadsFixture, "An MPC run shows the firmware's phase, not PID heat-up text",
                 "[pid][pid_progress]") {
    discover_extruder();
    panel.on_activate();
    Access::use_mpc(panel);
    start();
    REQUIRE(sent("MPC_CALIBRATE HEATER=extruder "));

    const auto phase_after = [&](const char* line) {
        client.dispatch_gcode_response(line);
        helix::ui::UpdateQueue::instance().drain();
        nozzle_at(150.0);
        return std::pair{progress_text(), subject_int("pid_cal_progress")};
    };
    // Kalico's control_mpc.py wording, as Klipper's respond_info marks it.
    const auto settle = phase_after("// Waiting for heater to drop below 45.0 degrees Celsius");
    const auto heatup = phase_after("// Performing heatup test, target is 220.0 degrees");
    const auto transfer =
        phase_after("// Performing ambient transfer tests, target is 236.0 degrees");
    CHECK(settle.first == "Waiting for heater to drop below 45.0 degrees Celsius");
    CHECK(heatup.first == "Performing heatup test, target is 220.0 degrees");
    CHECK(transfer.first == "Performing ambient transfer tests, target is 236.0 degrees");
    CHECK(settle.second > 0);
    CHECK(heatup.second > settle.second);
    CHECK(transfer.second > heatup.second);
}

// A run that finishes behind the screensaver waits on its result page, and the
// wake shows that page rather than resetting the panel.
TEST_CASE_METHOD(PidHeadsFixture, "An MPC result that lands behind the screensaver is kept",
                 "[pid][pid_progress]") {
    discover_extruder();
    panel.on_activate();
    Access::use_mpc(panel);
    start();
    REQUIRE(subject_int("pid_cal_state") == 1); // CALIBRATING
    client.clear_gcode_script_history();

    panel.on_deactivate(DeactivateReason::Suspended);
    client.dispatch_gcode_response("// Finished MPC calibration of heater 'extruder'\n"
                                   "// Measured:\n"
                                   "// block_heat_capacity=17.9784 [J/K]\n"
                                   "// sensor_responsiveness=0.0971234 [K/s/K]\n"
                                   "// ambient_transfer=0.0892993 [W/K]\n"
                                   "// fan_ambient_transfer=0.0892993, 0.0940654 [W/K]");
    REQUIRE(wait_until([&] {
        helix::ui::UpdateQueue::instance().drain();
        return subject_int("pid_cal_state") == 6; // REVIEW
    }));
    CHECK_FALSE(sent("SAVE_CONFIG"));
    panel.on_activate();
    CHECK(subject_int("pid_cal_state") == 6); // the result, not reset to IDLE

    // Leaving for real after a later suspend: the next visit starts fresh.
    panel.on_deactivate(DeactivateReason::Suspended);
    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.on_activate();
    CHECK(subject_int("pid_cal_state") == 0);
}

// Switching method rewrites the heater's config section, which firmware that
// supervises HelixScreen owns (#2154): there the run tunes the control the
// heater already uses.
TEST_CASE_METHOD(PidHeadsFixture,
                 "Under supervising firmware heater calibration keeps the heater's own control",
                 "[pid_cal][firmware_supervised]") {
    {
        helix::test::FirmwareSupervisedFor off(false);
        Access::detect_control_type(panel); // the mock's extruder runs PID
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(subject_int("cal_method_is_mpc") == 1); // MPC preselected...
        CHECK(subject_int("cal_needs_migration") == 1); // ...which needs a config change
    }
    helix::test::FirmwareSupervisedFor on(true);
    Access::detect_control_type(panel);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(subject_int("cal_method_is_mpc") == 0);
    CHECK(subject_int("cal_needs_migration") == 0);
}

OperationTimeoutGuard* PidHeadsFixture::abort_timed_out_run_and_restart() {
    discover_extruder();
    Access::activate(panel);
    Access::use_mpc(panel);
    client.force_next_gcode_error(MoonrakerErrorType::TIMEOUT, "Request timed out",
                                  "MPC_CALIBRATE");
    start();
    REQUIRE(wait_until([] {
        helix::ui::UpdateQueue::instance().drain();
        return helix::calibration::armed_idle_backstop() != nullptr;
    }));
    OperationTimeoutGuard* first_backstop = helix::calibration::armed_idle_backstop();
    REQUIRE(first_backstop->pending_timer() != nullptr);

    Access::abort_clicked(panel);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(subject_int("pid_cal_state") == 0); // IDLE
    start();
    REQUIRE(subject_int("pid_cal_state") == 1); // CALIBRATING, second run
    return first_backstop;
}

TEST_CASE_METHOD(PidHeadsFixture, "An aborted run's late answer never lands on the next run",
                 "[pid][pid_heads][2160]") {
    // Klipper is ready while a calibration runs; the abort's M112 shuts it down, and the first
    // run's collector concludes on that report.
    set_global_klippy(helix::KlippyState::READY);
    OperationTimeoutGuard* first_backstop = abort_timed_out_run_and_restart();

    // The first run concluded, so its backstop is no longer armed: never touch its timer.
    OperationTimeoutGuard* armed = helix::calibration::armed_idle_backstop();
    CHECK((armed != first_backstop || armed->pending_timer() == nullptr));
    fire_armed_backstop();

    CHECK(subject_int("pid_cal_state") == 1);
}

TEST_CASE_METHOD(PidHeadsFixture,
                 "An aborted run's backstop that comes due during the next run leaves it running",
                 "[pid][pid_heads][2160]") {
    // Klipper never reported ready, so the M112's SHUTDOWN is no stop this collector has seen
    // and the first run's backstop stays armed into the second run.
    set_global_klippy(helix::KlippyState::SHUTDOWN);
    OperationTimeoutGuard* first_backstop = abort_timed_out_run_and_restart();

    REQUIRE(helix::calibration::armed_idle_backstop() == first_backstop);
    REQUIRE(first_backstop->pending_timer() != nullptr);
    fire_armed_backstop();

    CHECK(subject_int("pid_cal_state") == 1);
}
