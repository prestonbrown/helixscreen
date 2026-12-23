// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_z_offset_calibration_send.cpp
 * @brief What the Z offset calibration panel sends, holds and records, alone and in a guided run.
 *
 * ZMOD persists SET_GCODE_OFFSET as `z - _TEST_POINT.temp_z_offset` (ghzserg/zmod#699), and
 * the variable outlives its print, so an idle accept clears it first. The same gate on the
 * tune overlay is in test_print_tune_zoffset_adjust.cpp.
 */

#include "ui_calibration_run_overlay.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_calibration_zoffset.h"
#include "ui_z_offset_indicator.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "calibration_run.h"
#include "calibration_run_steps.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "probe_sensor_manager.h"
#include "settings_manager.h"
#include "test_helpers/modal_answer.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/zoffset_calibration_test_access.h"
#include "tool_state.h"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterState;
using helix::ZOffsetCalibrationStrategy;
using nlohmann::json;

// One name each for the private sends the cases drive.
static void begin_calibration_of(ZOffsetCalibrationPanel& panel) {
    ZOffsetCalibrationTestAccess::begin_calibration(panel);
}

static void send_accept_of(ZOffsetCalibrationPanel& panel) {
    ZOffsetCalibrationTestAccess::send_accept(panel);
}

static void begin_probe_sequence_of(ZOffsetCalibrationPanel& panel) {
    ZOffsetCalibrationTestAccess::begin_probe_sequence(panel);
}

static void adjust_z_of(ZOffsetCalibrationPanel& panel, float delta) {
    ZOffsetCalibrationTestAccess::adjust_z(panel, delta);
}

namespace {

/// Seed the calibration strategy as a connected printer gets it, through its type:
/// the database names a firmware-managed and an endstop printer, and an unnamed
/// type takes the probe strategy once discovery has found a probe among @p objects.
void use_strategy(ZOffsetCalibrationStrategy strategy, json objects = json::array()) {
    auto& ps = get_printer_state();
    if (strategy == ZOffsetCalibrationStrategy::PROBE_CALIBRATE) {
        objects.push_back("probe");
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        ps.set_hardware(hw);
    }
    ps.set_printer_type_sync(strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED
                                 ? "FlashForge Adventurer 5X"
                             : strategy == ZOffsetCalibrationStrategy::ENDSTOP ? "FLSUN S1 / S1 Pro"
                                                                               : "Unknown Printer");
    REQUIRE(ps.profile_state().z_offset_calibration_strategy() == strategy);
}

/// Every script after the first ACCEPT; empty when none was sent.
std::vector<std::string> after_accept(const std::vector<std::string>& scripts) {
    const auto it = std::find(scripts.begin(), scripts.end(), "ACCEPT");
    return it == scripts.end() ? std::vector<std::string>{}
                               : std::vector<std::string>(it + 1, scripts.end());
}

/// An Eddy probe among the discovered probes; the probe manager is process-wide.
void discover_eddy() {
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"probe_eddy_current btt_eddy"}));
    helix::sensors::ProbeSensorManager::instance().discover(hw);
}

/// Klipper's manual probe session, open for the scope's life; the subject is
/// process-wide, so it is closed again on the way out.
class ManualProbeActive {
  public:
    explicit ManualProbeActive(bool active) {
        set(active);
    }
    ~ManualProbeActive() {
        set(false);
    }
    ManualProbeActive(const ManualProbeActive&) = delete;
    ManualProbeActive& operator=(const ManualProbeActive&) = delete;

  private:
    static void set(bool active) {
        lv_subject_set_int(
            get_printer_state().calibration_state().get_manual_probe_active_subject(),
            active ? 1 : 0);
    }
};

void drain_queue() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

/// Drain the chains a mock reply starts.
void settle_queue() {
    for (int i = 0; i < 20; ++i) {
        drain_queue();
    }
}

/// A panel on a mock printer.
struct PanelRig {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    ZOffsetCalibrationPanel panel;
    PanelRig() {
        panel.init_subjects();
        panel.set_api(&api);
    }
};

/// The probe manager is process-wide, and the calibrate command follows the probe's type.
void reset_probes() {
    auto& probes = helix::sensors::ProbeSensorManager::instance();
    probes.discover(helix::PrinterDiscovery{});
    probes.set_probe_type_override(helix::sensors::ProbeSensorType::STANDARD);
}

class CalibrationSendFixture : public LVGLUITestFixture {
  public:
    CalibrationSendFixture() {
        helix::PrinterStateTestAccess::reset(state());
        state().init_subjects(false);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        set_link(true);
        // The discovery snapshot persists on the process-wide state across test
        // cases; start each one plain so only set_zmod() cases see the provider.
        state().set_hardware(helix::PrinterDiscovery{});
        use_strategy(ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
        reset_probes();
    }

    ~CalibrationSendFixture() override {
        drain_queue();
    }

    helix::PrinterState& state() {
        return get_printer_state();
    }

    /// ZMOD-shaped discovery snapshot, as Moonraker's macro listing produces.
    void set_zmod() {
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"gcode_macro SAVE_ZMOD_DATA"}));
        state().set_hardware(std::move(hw));
    }

    void set_printing(bool printing) {
        state().update_from_status(
            json{{"print_stats", json{{"state", printing ? "printing" : "standby"}}}});
        drain_queue();
    }

    void set_link(bool up) {
        lv_subject_set_int(state().network_state().get_printer_connection_state_subject(),
                           static_cast<int>(up ? helix::ConnectionState::CONNECTED
                                               : helix::ConnectionState::DISCONNECTED));
        drain_queue();
    }

    void set_bed_target(double target) {
        state().update_from_status(
            json{{"heater_bed", json{{"temperature", 24.0}, {"target", target}}}});
        drain_queue();
    }

    /// Accept the calibrated -0.150 and return what went on the wire.
    std::string accept_sends() {
        PanelRig rig;
        ZOffsetCalibrationTestAccess::set_cumulative_delta(rig.panel, -0.15f);
        send_accept_of(rig.panel);
        drain_queue();
        return rig.client.last_send_script();
    }
};

} // namespace

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration accept: only an idle ZMOD clears the probe delta before the offset",
                 "[ui_integration][zoffset][zmod][regression]") {
    struct Row {
        const char* name;
        bool zmod, printing;
        const char* sent;
    };
    const Row rows[] = {
        {"no mechanism", false, false, "SET_GCODE_OFFSET Z=-0.150"},
        {"ZMOD idle", true, false,
         "SET_GCODE_VARIABLE MACRO=_TEST_POINT VARIABLE=temp_z_offset VALUE=0\n"
         "SET_GCODE_OFFSET Z=-0.150"},
        // Mid-print the variable is the live transient the override has to subtract.
        {"ZMOD printing", true, true, "SET_GCODE_OFFSET Z=-0.150"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        if (row.zmod) {
            set_zmod();
        }
        set_printing(row.printing);
        CHECK(accept_sends() == row.sent);
    }
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration accept: a firmware-managed accept is recorded as run",
                 "[ui_integration][zoffset][history]") {
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    set_printing(false);
    REQUIRE(history.entry("z_offset") == nullptr);

    accept_sends();

    const auto* entry = history.entry("z_offset");
    REQUIRE(entry != nullptr);
    CHECK(entry->values.at("z_offset").get<double>() == Catch::Approx(-0.15));
    history.clear();
}

// The per-printer Z-offset save setting (#1766)

namespace {

/// The per-printer save setting, back on Auto at the end of the scope.
struct SaveModeScope {
    explicit SaveModeScope(helix::zoffset::SaveMode mode) {
        helix::SettingsManager::instance().init_subjects();
        helix::SettingsManager::instance().set_z_offset_save_mode(static_cast<int>(mode));
    }
    ~SaveModeScope() {
        helix::SettingsManager::instance().set_z_offset_save_mode(
            static_cast<int>(helix::zoffset::SaveMode::Auto));
    }
};

/// ACCEPT a manual probe session, which stages the new z_offset for SAVE_CONFIG.
void accept_staged(PanelRig& rig) {
    helix::MoonrakerClientMockTestAccess::stage_config_change(rig.client, "probe", "z_offset",
                                                              "1.234");
    send_accept_of(rig.panel);
    settle_queue();
}

/// Accept a probe calibration with saving set to @p mode, taking Save to Config on a result
/// page, and return every script that went on the wire.
std::vector<std::string> probe_accept_scripts(
    helix::zoffset::SaveMode mode,
    ZOffsetCalibrationStrategy strategy = ZOffsetCalibrationStrategy::PROBE_CALIBRATE) {
    SaveModeScope saving(mode);
    use_strategy(strategy);
    PanelRig rig;
    accept_staged(rig);
    if (rig.panel.get_state() == ZOffsetCalibrationPanel::State::REVIEW) {
        ZOffsetCalibrationTestAccess::result_save(rig.panel);
        settle_queue();
    }
    return rig.client.gcode_script_history();
}

bool sent_any(const std::vector<std::string>& scripts, const std::string& needle) {
    return std::any_of(scripts.begin(), scripts.end(),
                       [&](const std::string& s) { return s.find(needle) != std::string::npos; });
}

} // namespace

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration accept: saving off accepts and records without writing the config",
                 "[ui_integration][zoffset][save-toggle][history]") {
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    const auto sent = probe_accept_scripts(helix::zoffset::SaveMode::Hide);
    CHECK(sent_any(sent, "ACCEPT"));
    CHECK_FALSE(sent_any(sent, "Z_OFFSET_APPLY"));
    CHECK_FALSE(sent_any(sent, "SAVE_CONFIG"));
    REQUIRE(history.entry("z_offset") != nullptr);
    CHECK(history.entry("z_offset")->values["z_offset"].get<double>() == Catch::Approx(1.234));
    history.clear();
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration accept: the result waits for Save to Config, Keep for Now or Discard",
                 "[ui_integration][zoffset][calibration_result][history]") {
    SaveModeScope saving(helix::zoffset::SaveMode::Show);
    use_strategy(ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
    PanelRig rig;
    accept_staged(rig);
    REQUIRE(rig.panel.get_state() == ZOffsetCalibrationPanel::State::REVIEW);
    // The page waits as long as the user reads it: the ACCEPT's timeout is over.
    CHECK_FALSE(ZOffsetCalibrationTestAccess::timeout_armed(rig.panel));
    CHECK(sent_any(rig.client.gcode_script_history(), "ACCEPT"));
    CHECK_FALSE(sent_any(rig.client.gcode_script_history(), "SAVE_CONFIG"));
    const int restarts = rig.client.call_count("printer.restart");
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    // The staged value SAVE_CONFIG writes, not the nozzle height at ACCEPT.
    const auto check_recorded = [&] {
        REQUIRE(history.entry("z_offset") != nullptr);
        CHECK(history.entry("z_offset")->values["z_offset"].get<double>() == Catch::Approx(1.234));
    };

    SECTION("Save to Config records once the restart confirms it") {
        ZOffsetCalibrationTestAccess::result_save(rig.panel);
        settle_queue();
        CHECK(sent_any(rig.client.gcode_script_history(), "SAVE_CONFIG"));
        state().set_klippy_state_sync(helix::KlippyState::STARTUP);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        settle_queue();
        check_recorded();
    }
    SECTION("Keep for Now leaves it staged") {
        ZOffsetCalibrationTestAccess::result_keep(rig.panel);
        settle_queue();
        check_recorded();
        CHECK_FALSE(sent_any(rig.client.gcode_script_history(), "SAVE_CONFIG"));
        CHECK(rig.client.call_count("printer.restart") == restarts);
    }
    SECTION("Save after a restart dropped it says so instead of saving") {
        helix::MoonrakerClientMockTestAccess::drop_pending_config(rig.client);
        ZOffsetCalibrationTestAccess::result_save(rig.panel);
        settle_queue();
        CHECK_FALSE(sent_any(rig.client.gcode_script_history(), "SAVE_CONFIG"));
        CHECK(rig.panel.get_state() == ZOffsetCalibrationPanel::State::ERROR);
    }
    SECTION("Discard restarts Klipper to drop it") {
        ZOffsetCalibrationTestAccess::result_discard(rig.panel);
        settle_queue();
        CHECK_FALSE(sent_any(rig.client.gcode_script_history(), "SAVE_CONFIG"));
        CHECK(rig.client.call_count("printer.restart") == restarts + 1);
        CHECK(history.entry("z_offset") == nullptr);
    }
    history.clear();
}

// Deactivation: only walking away abandons a run

namespace {

/// Deactivate a panel mid-probe for `reason` and return what went on the wire.
/// FIRMWARE_MANAGED's abort is the G90/G1 retract, so an empty string means no
/// abort was sent at all.
std::string abort_sends_for(DeactivateReason reason) {
    PanelRig rig;
    ZOffsetCalibrationTestAccess::force_state(rig.panel, ZOffsetCalibrationPanel::State::PROBING);
    rig.panel.on_deactivate(reason);
    drain_queue();
    return rig.client.last_send_script();
}

} // namespace

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration abort: only navigating away cancels a live run",
                 "[ui_integration][zoffset][1516]") {
    // At shutdown or a hot-reload rebuild the printer keeps executing the probe
    // under a UI that is going away; aborting would cancel a run nobody stopped.
    CHECK(abort_sends_for(DeactivateReason::NavigateAway) == "G90\nG1 Z5 F1000");
    CHECK(abort_sends_for(DeactivateReason::Shutdown).empty());
    CHECK(abort_sends_for(DeactivateReason::Rebuild).empty());
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration screensaver: a bed warm-up keeps its heat and its phase",
                 "[ui_integration][zoffset][1516]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state());
    auto& panel = get_global_zoffset_cal_panel();
    panel.init_subjects();
    panel.set_api(&api);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 1);
    lv_xml_get_event_cb(nullptr, "on_zoffset_start_clicked")(nullptr);
    REQUIRE(panel.get_state() == ZOffsetCalibrationPanel::State::WARMING);
    REQUIRE(client.last_send_script().rfind("M140 S", 0) == 0);
    const std::string warm = client.last_send_script();

    panel.on_deactivate(DeactivateReason::Suspended);
    panel.on_activate();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(client.last_send_script() == warm);
    CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::WARMING);

    // Leaving for real turns the bed off.
    panel.on_deactivate(DeactivateReason::NavigateAway);
    CHECK(client.last_send_script() == "M140 S0");
    lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 0);
    lv_event_cb_t retry = lv_xml_get_event_cb(nullptr, "on_zoffset_retry_clicked");
    REQUIRE(retry != nullptr);
    retry(nullptr);
    panel.set_api(nullptr);
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration screensaver: a finished result is still shown on wake",
                 "[ui_integration][zoffset][1516]") {
    PanelRig rig;
    auto& panel = rig.panel;
    panel.on_calibration_result(true, "");
    REQUIRE(panel.get_state() == ZOffsetCalibrationPanel::State::COMPLETE);

    panel.on_deactivate(DeactivateReason::Suspended);
    panel.on_activate();

    CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::COMPLETE);
}

namespace {

/// A calibration start's outcome: every script sent, and the panel's state
/// once it settles.
struct StartOutcome {
    std::vector<std::string> scripts;
    ZOffsetCalibrationPanel::State state = ZOffsetCalibrationPanel::State::IDLE;
};

/// Start a calibration on a homed printer with @p hw discovered. @p
/// travel_known gives it 0-350 XY travel; without it neither the travel nor
/// the plate is known. A @p strategy is pinned; none keeps the resolved one.
StartOutcome start_calibration(std::optional<ZOffsetCalibrationStrategy> strategy,
                               helix::PrinterDiscovery hw = {}, bool travel_known = true) {
    auto& ps = get_printer_state();
    if (strategy) {
        use_strategy(*strategy);
    }
    json toolhead{{"homed_axes", "xyz"}};
    if (travel_known) {
        toolhead["axis_minimum"] = json::array({0.0, 0.0, 0.0, 0.0});
        toolhead["axis_maximum"] = json::array({350.0, 350.0, 340.0, 0.0});
    }
    ps.update_from_status(json{{"toolhead", toolhead}});
    drain_queue();

    PanelRig rig;
    helix::writable_hardware(rig.api) = std::move(hw);
    begin_probe_sequence_of(rig.panel);
    drain_queue();
    return {rig.client.gcode_script_history(), rig.panel.get_state()};
}

/// Every line sent on start, joined, up to and including the one carrying
/// @p command; empty when @p command was never sent.
std::string start_script(std::optional<ZOffsetCalibrationStrategy> strategy,
                         const std::string& command, helix::PrinterDiscovery hw = {}) {
    std::string sent;
    for (const auto& s : start_calibration(strategy, std::move(hw)).scripts) {
        sent += sent.empty() ? s : "\n" + s;
        if (s.find(command) != std::string::npos) {
            return sent;
        }
    }
    return "";
}

} // namespace

// The head goes over the plate center before the calibrate command. Only a probe's reading
// point shifts by its XY offset; a paper test and a scan probe read at the nozzle.
TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration start: the strategy and the probe pick the script",
                 "[ui_integration][zoffset][zoffset_center][zoffset_strategy][probe][eddy][1994]"
                 "[2263]") {
    using S = ZOffsetCalibrationStrategy;
    enum class Probes { None, Contact, Eddy, Cartographer, LoadCellHoldsZ };
    const std::string center = "G90\nG1 Z5.0 F600\nG1 X175.0 Y175.0 F6000\n";
    const std::string paper = center + "G1 Z0.1 F300";
    const std::string eddy = center + "PROBE_EDDY_CURRENT_CALIBRATE CHIP=btt_eddy";
    struct Row {
        const char* name;
        S strategy;
        Probes probes;
        const char* offset_of; // the object publishing an XY offset of (-40, 10)
        const char* command;
        std::string script;
    };
    const Row rows[] = {
        {"probe", S::PROBE_CALIBRATE, Probes::None, nullptr, "PROBE_CALIBRATE",
         center + "PROBE_CALIBRATE"},
        {"endstop", S::ENDSTOP, Probes::None, nullptr, "Z_ENDSTOP_CALIBRATE",
         center + "Z_ENDSTOP_CALIBRATE"},
        {"firmware-managed", S::FIRMWARE_MANAGED, Probes::None, nullptr, "G1 Z0.1", paper},
        {"probe with an XY offset", S::PROBE_CALIBRATE, Probes::None, "probe", "PROBE_CALIBRATE",
         "G90\nG1 Z5.0 F600\nG1 X215.0 Y165.0 F6000\nPROBE_CALIBRATE"},
        {"paper test with a probe offset", S::FIRMWARE_MANAGED, Probes::None, "probe", "G1 Z0.1",
         paper},
        {"contact probe, firmware-managed", S::FIRMWARE_MANAGED, Probes::Contact, nullptr,
         "G1 Z0.1", paper},
        {"eddy", S::PROBE_CALIBRATE, Probes::Eddy, "probe_eddy_current btt_eddy",
         "PROBE_EDDY_CURRENT_CALIBRATE", eddy},
        {"eddy, firmware-managed", S::FIRMWARE_MANAGED, Probes::Eddy, nullptr,
         "PROBE_EDDY_CURRENT_CALIBRATE", eddy},
        // A K2 Plus with a Cartographer added: the Cartographer registers Klipper's probe
        // object and the nozzle load cell stays a probe of its own.
        {"Cartographer", S::FIRMWARE_MANAGED, Probes::Cartographer, nullptr,
         "CARTOGRAPHER_SCAN_CALIBRATE", center + "CARTOGRAPHER_SCAN_CALIBRATE"},
        {"load cell holding Z_PROBE", S::FIRMWARE_MANAGED, Probes::LoadCellHoldsZ, nullptr,
         "G1 Z0.1", paper},
    };
    auto& probes = helix::sensors::ProbeSensorManager::instance();
    for (const auto& row : rows) {
        INFO(row.name);
        reset_probes();
        state().set_hardware(helix::PrinterDiscovery{});
        helix::PrinterDiscovery found;
        if (row.probes == Probes::Contact) {
            found.parse_objects(json::array({"probe"}));
            probes.discover(found);
            REQUIRE_FALSE(probes.get_sensors().empty());
        } else if (row.probes == Probes::Eddy) {
            discover_eddy();
        } else if (row.probes != Probes::None) {
            found.parse_objects(json::array({"probe", "cartographer"}));
            found.parse_config_keys(json{{"cartographer", {{"register_as_probe", "True"}}},
                                         {"load_cell_probe", {{"register_as_probe", "False"}}}});
            probes.discover(found);
            REQUIRE(probes.get_sensors().size() == 2);
            if (row.probes == Probes::LoadCellHoldsZ) {
                probes.set_role("load_cell_probe",
                                static_cast<uint8_t>(helix::sensors::ProbeSensorRole::Z_PROBE));
            }
        }
        helix::PrinterDiscovery hw;
        if (row.offset_of) {
            hw.parse_probe_xy_offset(
                json{{row.offset_of, {{"x_offset", -40.0}, {"y_offset", 10.0}}}});
        }
        CHECK(start_script(row.strategy, row.command, std::move(hw)) == row.script);
    }
}

TEST_CASE_METHOD(
    CalibrationSendFixture,
    "Calibration start: a probe printer that homes Z on a switch calibrates the endstop",
    "[ui_integration][zoffset][zoffset_strategy]") {
    // A stock Voron 2.4: a probe for QGL and mesh, Z homed on its switch. Z0 is
    // the endstop, so PROBE_CALIBRATE would save a z_offset that moves nothing.
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"gcode_move", "toolhead", "probe", "quad_gantry_level"}));
    hw.parse_config_keys(json{{"printer", {{"kinematics", "corexy"}}}});
    hw.parse_z_position_endstop(json{{"stepper_z", {{"position_endstop", 0.5}}}});
    state().set_hardware(hw);
    state().set_printer_type_sync("Unknown Printer");

    const std::string sent = start_script(std::nullopt, "_CALIBRATE", hw);
    CHECK(sent.find("Z_ENDSTOP_CALIBRATE") != std::string::npos);
    CHECK(sent.find("PROBE_CALIBRATE") == std::string::npos);
}

// ACCEPT already staged the calibrated value; a baby-step apply would replace it with "loaded
// at start minus the live gcode offset".
TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration accept: only SAVE_CONFIG follows the ACCEPT that staged the value",
                 "[ui_integration][zoffset][save-toggle][eddy][1994]") {
    using S = ZOffsetCalibrationStrategy;
    struct Row {
        const char* name;
        bool eddy;
        S strategy;
        double live_z;
    };
    const Row rows[] = {
        {"eddy, firmware-managed", true, S::FIRMWARE_MANAGED, 0.0},
        {"eddy", true, S::PROBE_CALIBRATE, 0.0},
        {"probe with a live offset", false, S::PROBE_CALIBRATE, -0.2},
        {"endstop with a live offset", false, S::ENDSTOP, -0.2},
    };
    auto& ps = get_printer_state();
    for (const auto& row : rows) {
        INFO(row.name);
        reset_probes();
        ps.set_hardware(helix::PrinterDiscovery{});
        if (row.eddy) {
            discover_eddy();
        }
        ps.update_from_status(
            json{{"gcode_move", {{"homing_origin", {0.0, 0.0, row.live_z, 0.0}}}}});
        drain_queue();
        REQUIRE(lv_subject_get_int(ps.motion_state().get_gcode_z_offset_subject()) ==
                static_cast<int>(row.live_z * 1000));
        const auto sent = probe_accept_scripts(helix::zoffset::SaveMode::Show, row.strategy);
        CHECK_FALSE(sent_any(sent, "SET_GCODE_OFFSET"));
        CHECK_FALSE(sent_any(sent, "Z_OFFSET_APPLY"));
        CHECK(after_accept(sent) == std::vector<std::string>{"SAVE_CONFIG"});
    }
}

// A failed run leaves Klipper in manual probe mode, which holds a dialog open in
// Mainsail and Fluidd until someone aborts by hand.
TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration abort: ABORT ends only a session this run owns or one left open",
                 "[ui_integration][zoffset][abort]") {
    using State = ZOffsetCalibrationPanel::State;
    using S = ZOffsetCalibrationStrategy;
    enum class End { Failure, Retry, Leave };
    struct Row {
        const char* name;
        S strategy;
        bool session_open, adjusting;
        End end;
        const char* sent;
        State state;
    };
    const Row rows[] = {
        {"failure, session open", S::FIRMWARE_MANAGED, true, false, End::Failure, "ABORT",
         State::ERROR},
        {"failure, none open", S::FIRMWARE_MANAGED, false, false, End::Failure, "", State::ERROR},
        {"retry, session open", S::FIRMWARE_MANAGED, true, false, End::Retry, "ABORT", State::IDLE},
        {"idle panel leaves another client's", S::FIRMWARE_MANAGED, true, false, End::Leave, "",
         State::IDLE},
        {"leaving a probe run", S::PROBE_CALIBRATE, false, true, End::Leave, "ABORT", State::IDLE},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        use_strategy(row.strategy);
        PanelRig rig;
        auto& panel = row.end == End::Retry ? get_global_zoffset_cal_panel() : rig.panel;
        panel.init_subjects();
        panel.set_api(&rig.api);
        ManualProbeActive session(row.session_open);
        if (row.adjusting) {
            ZOffsetCalibrationTestAccess::force_state(panel, State::ADJUSTING);
        }
        if (row.end == End::Failure) {
            panel.on_calibration_result(false, "test failure");
        } else if (row.end == End::Retry) {
            lv_event_cb_t retry = lv_xml_get_event_cb(nullptr, "on_zoffset_retry_clicked");
            REQUIRE(retry != nullptr);
            retry(nullptr);
        } else {
            panel.on_deactivate(DeactivateReason::NavigateAway);
        }
        CHECK(rig.client.last_send_script() == row.sent);
        CHECK(panel.get_state() == row.state);
        panel.set_api(nullptr);
    }
}

// The strategy is fixed when the run starts: a rediscovery that drops the eddy
// mid-session must not turn the open manual probe's jogs and Accept into
// G1 and SET_GCODE_OFFSET.
TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration session: losing the eddy mid-run keeps the run's commands, not the "
                 "next run's",
                 "[ui_integration][zoffset][eddy][1994]") {
    auto& ps = get_printer_state();
    helix::PrinterStateTestAccess::pin_z_offset_strategy(
        ps, ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    ps.update_from_status(json{{"toolhead",
                                {{"homed_axes", "xyz"},
                                 {"axis_minimum", json::array({0.0, 0.0, 0.0, 0.0})},
                                 {"axis_maximum", json::array({350.0, 350.0, 340.0, 0.0})}}}});
    drain_queue();
    discover_eddy();

    PanelRig rig;
    begin_probe_sequence_of(rig.panel);
    drain_queue();
    REQUIRE(rig.client.last_send_script().find("PROBE_EDDY_CURRENT_CALIBRATE") !=
            std::string::npos);

    helix::sensors::ProbeSensorManager::instance().discover(helix::PrinterDiscovery{});
    REQUIRE(helix::sensors::ProbeSensorManager::instance().get_sensors().empty());

    adjust_z_of(rig.panel, -0.05f);
    drain_queue();
    CHECK(rig.client.last_send_script() == "TESTZ Z=-0.050");

    SECTION("accept") {
        send_accept_of(rig.panel);
        drain_queue();
        CHECK(sent_any(rig.client.gcode_script_history(), "ACCEPT"));
        CHECK_FALSE(sent_any(rig.client.gcode_script_history(), "SET_GCODE_OFFSET"));
    }
    SECTION("abort") {
        ZOffsetCalibrationTestAccess::force_state(rig.panel,
                                                  ZOffsetCalibrationPanel::State::ADJUSTING);
        rig.panel.on_deactivate(DeactivateReason::NavigateAway);
        drain_queue();
        CHECK(rig.client.last_send_script() == "ABORT");
    }
    SECTION("a finished run releases its strategy") {
        rig.panel.on_calibration_result(false, "probe failed");
        rig.client.clear_gcode_script_history();
        adjust_z_of(rig.panel, 0.05f);
        drain_queue();
        CHECK(sent_any(rig.client.gcode_script_history(), "G1 Z0.050 F300"));
        CHECK_FALSE(sent_any(rig.client.gcode_script_history(), "TESTZ"));
    }
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration start: QIDI zeroes the offset its last print left before the "
                 "paper test",
                 "[ui_integration][zoffset][zoffset_center][qidi][2234]") {
    // QIDI's PRINT_END leaves the print's offset applied. The accept sets the
    // result absolutely, so a paper test run on top of -0.090 would store a
    // value 0.090 off: zero it first, as QIDI's own M4029 does.
    get_printer_state().update_from_status(
        json{{"gcode_move", {{"homing_origin", {0.0, 0.0, -0.09, 0.0}}}}});
    drain_queue();
    auto qidi = [] {
        helix::PrinterDiscovery hw;
        hw.parse_objects(
            json::array({"save_variables", "gcode_macro save_zoffset", "gcode_macro set_zoffset"}));
        return hw;
    };
    CHECK(start_script(ZOffsetCalibrationStrategy::FIRMWARE_MANAGED, "G1 Z0.1", qidi()) ==
          "SET_GCODE_OFFSET Z=0 MOVE=0\nG90\nG1 Z5.0 F600\nG1 X175.0 Y175.0 F6000\nG1 Z0.1 F300");

    // ZMOD stores every SET_GCODE_OFFSET: a zero there would overwrite the
    // stored offset before anything is calibrated.
    helix::PrinterDiscovery zmod;
    zmod.parse_objects(json::array({"save_variables", "gcode_macro SAVE_ZMOD_DATA"}));
    CHECK(start_script(ZOffsetCalibrationStrategy::FIRMWARE_MANAGED, "G1 Z0.1", std::move(zmod))
              .rfind("SET_GCODE_OFFSET", 0) != 0);
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration abort: QIDI gets back the offset the start cleared",
                 "[ui_integration][zoffset][zoffset_center][qidi][2234]") {
    auto& ps = get_printer_state();
    helix::PrinterStateTestAccess::pin_z_offset_strategy(
        ps, ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    ps.update_from_status(json{{"toolhead",
                                {{"homed_axes", "xyz"},
                                 {"axis_minimum", {0.0, 0.0, 0.0, 0.0}},
                                 {"axis_maximum", {350.0, 350.0, 340.0, 0.0}}}},
                               {"gcode_move", {{"homing_origin", {0.0, 0.0, -0.09, 0.0}}}}});
    drain_queue();

    PanelRig rig;
    auto& panel = rig.panel;
    auto& client = rig.client;
    helix::writable_hardware(rig.api).parse_objects(
        json::array({"save_variables", "gcode_macro save_zoffset", "gcode_macro set_zoffset"}));
    begin_probe_sequence_of(panel);
    drain_queue();
    REQUIRE(client.gcode_script_history().front().rfind("SET_GCODE_OFFSET Z=0 MOVE=0", 0) == 0);

    ZOffsetCalibrationTestAccess::force_state(panel, ZOffsetCalibrationPanel::State::ADJUSTING);
    ZOffsetCalibrationTestAccess::send_abort(panel);
    drain_queue();
    const auto& sent = client.gcode_script_history();
    CHECK(std::any_of(sent.begin(), sent.end(), [](const std::string& s) {
        return s.find("SET_GCODE_OFFSET Z=-0.090 MOVE=0") != std::string::npos;
    }));
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration start: the manual gcode offset refuses an unknown plate",
                 "[ui_integration][zoffset][zoffset_center]") {
    // Lowering to Z0.1 at a guessed XY can put the nozzle off the plate.
    const auto start = start_calibration(ZOffsetCalibrationStrategy::FIRMWARE_MANAGED, {}, false);
    CHECK(start.scripts.empty());
    CHECK(start.state == ZOffsetCalibrationPanel::State::ERROR);
}

TEST_CASE_METHOD(CalibrationSendFixture,
                 "Calibration adjust: the Z adjuster steps the probe and feeds its tape",
                 "[ui_integration][zoffset][z_adjuster]") {
    use_strategy(ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
    PanelRig rig;
    auto& panel = rig.panel;
    auto& client = rig.client;
    ZOffsetCalibrationTestAccess::force_state(panel, ZOffsetCalibrationPanel::State::ADJUSTING);
    const auto subject_int = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    };

    ZOffsetCalibrationTestAccess::pick_step(panel, 0);
    CHECK(subject_int("zoffset_step") == 0);
    CHECK(subject_int("zoffset_step_microns") == 10);
    ZOffsetCalibrationTestAccess::nudge(panel, -1);
    drain_queue();
    CHECK(client.last_send_script() == "TESTZ Z=-0.010");

    ZOffsetCalibrationTestAccess::pick_step(panel, 3);
    CHECK(subject_int("zoffset_step_microns") == 1000);
    ZOffsetCalibrationTestAccess::nudge(panel, 1);
    drain_queue();
    CHECK(client.last_send_script() == "TESTZ Z=1.000");

    // The tape shows the manual probe's Z.
    panel.update_z_position(4.25f);
    CHECK(subject_int("zoffset_z_microns") == 4250);
}

// --- reference tool --------------------------------------------------------

namespace {

/// A klipper-toolchanger rig on the probe strategy, with the dialog layer up.
class ToolGateFixture : public CalibrationSendFixture {
  public:
    ToolGateFixture() {
        helix::ui::modal_init_subjects();
        const json objects = json::array(
            {"gcode_move", "toolhead", "extruder", "toolchanger", "tool T0", "tool T1"});
        use_strategy(ZOffsetCalibrationStrategy::PROBE_CALIBRATE, objects);
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        helix::ToolState::instance().init_tools(hw);
    }

    ~ToolGateFixture() override {
        while (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
        }
        helix::ToolState::instance().init_tools(helix::PrinterDiscovery{});
        drain_queue();
    }

    void mount(int tool_number) {
        helix::ToolState::instance().update_from_status(
            json{{"toolchanger", json{{"tool_number", tool_number}}}});
        REQUIRE(helix::ToolState::instance().active_tool_index() == tool_number);
    }

    void start() {
        ZOffsetCalibrationTestAccess::start_calibration(panel);
        drain_queue();
        process_lvgl(50);
    }

    /// Press one of the open dialog's buttons by name.
    void press(const char* button) {
        lv_obj_t* dialog = Modal::get_top();
        REQUIRE(dialog != nullptr);
        lv_obj_t* btn = lv_obj_find_by_name(dialog, button);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        drain_queue();
        process_lvgl(50);
    }

    PanelRig rig;
    MoonrakerClientMock& client = rig.client;
    ZOffsetCalibrationPanel& panel = rig.panel;
};

/// Per-head storage on for one case, whatever the case does.
struct PerHeadScope {
    PerHeadScope() {
        get_printer_state().profile_state().set_z_offset_per_head(true);
    }
    ~PerHeadScope() {
        get_printer_state().profile_state().set_z_offset_per_head(false);
    }
};

} // namespace

namespace {
/// An eddy probe for one case; the probe manager is process-wide.
struct EddyScope {
    EddyScope() {
        discover_eddy();
    }
    ~EddyScope() {
        helix::sensors::ProbeSensorManager::instance().discover(helix::PrinterDiscovery{});
    }
};
} // namespace

TEST_CASE_METHOD(ToolGateFixture,
                 "Calibration start: any tool but the reference one asks, and only Continue on "
                 "an idle visible panel starts",
                 "[zoffset][calibration][reference_tool][eddy][1994]") {
    enum class Answer { None, Continue, Cancel, Leave };
    struct Row {
        const char* name;
        int mounted;
        Answer answer;
        bool asked, started;
        bool visible = true, printing = false, eddy = false;
    };
    const Row row = GENERATE(values<Row>({
        {"reference tool", 0, Answer::None, false, true},
        {"another tool, Continue", 1, Answer::Continue, true, true},
        {"another tool, Cancel", 1, Answer::Cancel, true, false},
        {"unknown tool", -1, Answer::Cancel, true, false},
        {"a print started meanwhile", 1, Answer::Continue, true, false, true, true},
        // Never activated reads exactly as deactivated.
        {"panel not on screen", 1, Answer::Continue, true, false, false},
        {"leaving closes the question", 1, Answer::Leave, true, false},
        // An eddy on a firmware-managed printer runs its own probe calibration.
        {"eddy, firmware-managed", 1, Answer::None, true, false, true, false, true},
    }));
    INFO(row.name);
    std::optional<EddyScope> eddy;
    if (row.eddy) {
        helix::PrinterStateTestAccess::pin_z_offset_strategy(
            get_printer_state(), ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
        eddy.emplace();
    }
    if (row.visible) {
        panel.on_activate();
    }
    mount(row.mounted);
    start();
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE((dialog != nullptr) == row.asked);
    if (row.asked) {
        CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::IDLE);
        CHECK(client.last_send_script().empty());
        start(); // a second Start asks nothing more
        CHECK(Modal::get_top() == dialog);
    }
    if (row.printing) {
        get_printer_state().update_from_status(json{{"print_stats", {{"state", "printing"}}}});
        drain_queue();
        REQUIRE(lv_subject_get_int(get_printer_state().print_state().get_print_active_subject()) !=
                0);
    }
    if (row.answer == Answer::Continue) {
        press("btn_primary");
    } else if (row.answer == Answer::Cancel) {
        press("btn_secondary");
    } else if (row.answer == Answer::Leave) {
        panel.on_deactivate(DeactivateReason::NavigateAway);
        process_lvgl(400);
        CHECK(Modal::get_top() == nullptr);
        panel.on_activate();
    }
    CHECK(client.last_send_script().empty() != row.started);
    CHECK((panel.get_state() != ZOffsetCalibrationPanel::State::IDLE) == row.started);
    CHECK(panel.get_state() != ZOffsetCalibrationPanel::State::ERROR);
    if (row.answer == Answer::Cancel || row.answer == Answer::Leave) {
        start(); // and Start asks again
        CHECK(Modal::get_top() != nullptr);
    }
    if (row.printing) {
        get_printer_state().update_from_status(json{{"print_stats", {{"state", "standby"}}}});
        drain_queue();
    }
}

// A manual probe session the panel did not start keeps the strategy it was
// picked up with: a rediscovery that drops the eddy must not turn its jogs into G1.
TEST_CASE_METHOD(ToolGateFixture,
                 "Calibration session: a session picked up from Klipper keeps its strategy",
                 "[zoffset][eddy][1994]") {
    helix::PrinterStateTestAccess::pin_z_offset_strategy(
        get_printer_state(), ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    EddyScope eddy;
    std::optional<ManualProbeActive> session;
    SECTION("running when the panel opens") {
        session.emplace(true);
        panel.on_activate();
    }
    SECTION("starting while the panel is open") {
        panel.init_subjects();
        REQUIRE(panel.create(test_screen()) != nullptr);
        panel.on_activate();
        REQUIRE(panel.get_state() == ZOffsetCalibrationPanel::State::IDLE);
        session.emplace(true);
        drain_queue();
    }
    REQUIRE(panel.get_state() == ZOffsetCalibrationPanel::State::ADJUSTING);

    helix::sensors::ProbeSensorManager::instance().discover(helix::PrinterDiscovery{});
    adjust_z_of(panel, -0.05f);
    drain_queue();
    CHECK(client.last_send_script() == "TESTZ Z=-0.050");
}

// --- per-head offsets -------------------------------------------------------

TEST_CASE_METHOD(ToolGateFixture,
                 "Calibration start: a firmware-managed printer that applies head offsets at "
                 "pickup refuses",
                 "[zoffset][calibration][per_head]") {
    // Its Accept would end in an absolute SET_GCODE_OFFSET on the mounted head.
    use_strategy(ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    PerHeadScope per_head;
    panel.on_activate();
    mount(0);
    start();
    CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::ERROR);
    CHECK(client.last_send_script().empty());
}

TEST_CASE_METHOD(ToolGateFixture, "Calibration start: per-head offsets keep the probe calibration",
                 "[zoffset][calibration][per_head]") {
    // PROBE_CALIBRATE stores the probe's z_offset, which a pickup leaves alone
    // (WonderMaker ZR: head offsets measured against T0's probe).
    PerHeadScope per_head;
    panel.on_activate();
    mount(0);
    start();
    CHECK(panel.get_state() != ZOffsetCalibrationPanel::State::ERROR);
    CHECK(panel.get_state() != ZOffsetCalibrationPanel::State::IDLE);
    CHECK_FALSE(client.last_send_script().empty());
}

namespace {

/// A WonderMaker ZR: the probe sits on T0's head, and the backend names the mounted head.
class ZrToolGateFixture : public ToolGateFixture {
  public:
    ZrToolGateFixture() {
        const json objects = json::array(
            {"gcode_move", "toolhead", "extruder", "extruder1", "custom_hall", "save_variables",
             "filament_switch_sensor docked0", "filament_switch_sensor docked1"});
        use_strategy(ZOffsetCalibrationStrategy::PROBE_CALIBRATE, objects);
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        helix::ToolState::instance().init_tools(hw);
    }
    ~ZrToolGateFixture() override {
        helix::ToolState::instance().clear_backend_active_tool();
    }
    void mount_head(int index) {
        helix::ToolState::instance().set_backend_active_tool(index);
    }
};

} // namespace

TEST_CASE_METHOD(ZrToolGateFixture,
                 "Calibration start: a probe on T0's head starts on T0 and refuses any other",
                 "[zoffset][calibration][reference_tool]") {
    panel.on_activate();
    const auto [mounted, starts] = GENERATE(table<int, bool>({{0, true}, {1, false}, {-1, false}}));
    CAPTURE(mounted);
    mount_head(mounted);
    start();
    CHECK(Modal::get_top() == nullptr); // decided outright, not asked
    CHECK((panel.get_state() == ZOffsetCalibrationPanel::State::ERROR) != starts);
    CHECK(panel.get_state() != ZOffsetCalibrationPanel::State::IDLE);
    CHECK(client.last_send_script().empty() != starts);
}

TEST_CASE_METHOD(
    CalibrationSendFixture,
    "Calibration accept: a printer that applies head offsets at pickup sends no offset",
    "[zoffset][calibration][per_head]") {
    PerHeadScope per_head;
    // The flow opened by a manual probe that was already running at connect,
    // with a jog total that would put -0.150 on a head running at +3.4.
    const std::string sent = accept_sends();
    CHECK(sent.find("SET_GCODE_OFFSET") == std::string::npos);
}

namespace {

bool sent_off(MoonrakerClientMock& client) {
    const auto& history = client.gcode_script_history();
    return std::find(history.begin(), history.end(), "M140 S0") != history.end();
}

} // namespace

TEST_CASE_METHOD(CalibrationSendFixture, "Calibration warm-up holds SIGTERM for the bed it warmed",
                 "[zoffset][heater_hold]") {
    const bool already_heating = GENERATE(false, true);
    set_bed_target(already_heating ? 60.0 : 0.0);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state());
    auto panel = std::make_unique<ZOffsetCalibrationPanel>();
    panel->set_api(&api);
    panel->init_subjects();
    lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 1);
    begin_calibration_of(*panel);
    drain_queue();
    if (already_heating) {
        // A bed someone else is heating is theirs to turn off.
        CHECK_FALSE(panel->holds_owned_heat());
        client.clear_gcode_script_history();
        panel->before_disconnect();
        CHECK_FALSE(sent_off(client));
        lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 0);
        return;
    }
    REQUIRE(panel->get_state() == ZOffsetCalibrationPanel::State::WARMING);
    REQUIRE(panel->holds_owned_heat());
    CHECK(helix::CleanupHold::any_held_signal_safe());
    set_bed_target(45.0);

    SECTION("shutdown clears the bed and sends nothing that moves") {
        client.clear_gcode_script_history();
        panel->before_disconnect();
        drain_queue();
        CHECK(client.gcode_script_history() == std::vector<std::string>{"M140 S0"});
        CHECK(panel->get_state() == ZOffsetCalibrationPanel::State::IDLE);
        CHECK_FALSE(panel->holds_owned_heat());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }

    SECTION("shutdown leaves a target someone has set since") {
        set_bed_target(90.0);
        client.clear_gcode_script_history();
        panel->before_disconnect();
        CHECK_FALSE(sent_off(client));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("a second run started while the first owes its off holds the bed") {
        set_link(false);
        panel->on_calibration_result(false, "connection lost");
        set_link(true);
        begin_calibration_of(*panel);
        drain_queue();
        REQUIRE(panel->get_state() == ZOffsetCalibrationPanel::State::WARMING);
        CHECK(panel->holds_owned_heat());
        client.clear_gcode_script_history();
        panel->before_disconnect();
        CHECK(sent_off(client));
    }

    SECTION("shutdown leaves the bed to a job that has started") {
        set_printing(true);
        client.clear_gcode_script_history();
        panel->before_disconnect();
        CHECK_FALSE(sent_off(client));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("moving on to probing keeps the bed") {
        state().update_from_status(
            json{{"toolhead",
                  {{"homed_axes", "xyz"},
                   {"axis_minimum", json::array({0.0, 0.0, 0.0, 0.0})},
                   {"axis_maximum", json::array({350.0, 350.0, 340.0, 0.0})}}}});
        client.clear_gcode_script_history();
        begin_probe_sequence_of(*panel);
        // The mock answers at once, so the run may already be adjusting.
        const auto running = panel->get_state();
        REQUIRE((running == ZOffsetCalibrationPanel::State::PROBING ||
                 running == ZOffsetCalibrationPanel::State::ADJUSTING));
        CHECK_FALSE(sent_off(client));
        CHECK(panel->holds_owned_heat());

        SECTION("and a re-activation mid-run keeps the run and the bed") {
            client.clear_gcode_script_history();
            panel->on_activate();
            CHECK(panel->get_state() == running);
            CHECK_FALSE(sent_off(client));
            CHECK(panel->holds_owned_heat());
        }
    }

    SECTION("a failed run clears the bed while the panel stays open") {
        client.clear_gcode_script_history();
        panel->on_calibration_result(false, "failed");
        CHECK(sent_off(client));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("a finished run clears the bed") {
        client.clear_gcode_script_history();
        panel->on_calibration_result(true, "");
        CHECK(sent_off(client));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("destroying the panel releases") {
        panel.reset();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
}

// Guided run: open_for_run() stages the result and hands it back on Continue

namespace {

class ZOffsetRunFixture : public CalibrationSendFixture {
  public:
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    ZOffsetCalibrationPanel& panel = get_global_zoffset_cal_panel();
    std::vector<std::pair<bool, ZOffsetCalibrationStrategy>> done;

    ZOffsetRunFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        // The panel's notes bind printer subjects by name, as the app registers them.
        helix::PrinterStateTestAccess::reset(state());
        state().init_subjects(true);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        set_link(true);
        state().set_hardware(helix::PrinterDiscovery{});
        helix::SettingsManager::instance().init_subjects();
        helix::zoffset::deinit_save_available_subject();
        helix::zoffset::init_save_available_subject(true);
        use_strategy(ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
    }

    ~ZOffsetRunFixture() override {
        if (panel.get_root()) {
            NavigationManager::instance().go_back();
            settle();
        }
        panel.set_api(nullptr);
        helix::SettingsManager::instance().set_z_offset_save_mode(
            static_cast<int>(helix::zoffset::SaveMode::Auto));
        helix::zoffset::deinit_save_available_subject();
    }

    static void set_save_mode(helix::zoffset::SaveMode mode) {
        helix::SettingsManager::instance().set_z_offset_save_mode(static_cast<int>(mode));
    }

    void open(bool warm_bed = false) {
        panel.open_for_run(
            &api, 0, 1, warm_bed,
            [this](ZOffsetCalibrationPanel::RunEnd end, float, ZOffsetCalibrationStrategy s) {
                done.emplace_back(end == ZOffsetCalibrationPanel::RunEnd::Accepted, s);
            });
        settle();
        REQUIRE(panel.get_root() != nullptr);
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    bool hidden(const char* name) const {
        lv_obj_t* obj = lv_obj_find_by_name(panel.get_root(), name);
        REQUIRE(obj != nullptr);
        return lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
};

} // namespace

TEST_CASE_METHOD(ZOffsetRunFixture,
                 "Calibration run: accept stages the result, waits as long as a probe, and "
                 "Continue hands it back",
                 "[ui_integration][zoffset][zoffset_run]") {
    // Saving on: outside a run, a probe's accept would save the config.
    set_save_mode(helix::zoffset::SaveMode::Show);
    open();
    client.defer_next("printer.gcode.script");
    send_accept_of(panel);
    settle();
    REQUIRE(client.last_send_script() == "ACCEPT");
    CHECK(client.last_send_timeout_ms() >= IAdvancedAPI::kProbingTimeoutMs);
    CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::SAVING);

    // A scan probe's ACCEPT answers after its sweep, past the 30 s a config save gets.
    process_lvgl(31000);
    CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::SAVING);

    client.fire_deferred("printer.gcode.script");
    for (int i = 0; i < 20; ++i) {
        settle();
    }
    CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::COMPLETE);
    CHECK_FALSE(sent_any(client.gcode_script_history(), "SAVE_CONFIG"));
    CHECK_FALSE(sent_any(client.gcode_script_history(), "Z_OFFSET_APPLY"));
    REQUIRE(done.empty());

    lv_event_cb_t on_continue = lv_xml_get_event_cb(nullptr, "on_zoffset_continue_clicked");
    REQUIRE(on_continue != nullptr);
    on_continue(nullptr);
    // The run's chrome stays while the panel slides out, and goes once it is gone.
    lv_subject_t* run_mode = lv_xml_get_subject(nullptr, "zoffset_cal_run_mode");
    REQUIRE(run_mode != nullptr);
    CHECK(lv_subject_get_int(run_mode) == 1);
    settle();
    REQUIRE(done.size() == 1);
    CHECK(done[0].first);
    CHECK(done[0].second == ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
    for (int i = 0; i < 8; ++i) {
        settle();
    }
    CHECK(lv_subject_get_int(run_mode) == 0);
}

namespace {

/// A Z offset step and a heater step, as a guided run takes them, with @p options.
std::vector<std::unique_ptr<helix::calibration::CalibrationStep>>
zoffset_then_heaters(const helix::calibration::RunOptions& options) {
    using namespace helix::calibration;
    StepInfo zoffset;
    zoffset.kind = StepKind::ZOffset;
    zoffset.id = "z_offset";
    zoffset.name = "Z offset";
    StepInfo heaters;
    heaters.kind = StepKind::Heaters;
    heaters.id = "heaters";
    heaters.name = "Heaters";
    std::vector<std::unique_ptr<CalibrationStep>> steps;
    steps.push_back(make_run_step(zoffset, options));
    steps.push_back(make_run_step(heaters, options));
    return steps;
}

bool sent_bed_heat(const std::vector<std::string>& scripts) {
    return std::any_of(scripts.begin(), scripts.end(), [](const std::string& s) {
        return s.rfind("M140 S", 0) == 0 && s != "M140 S0";
    });
}

} // namespace

TEST_CASE_METHOD(ZOffsetRunFixture,
                 "Calibration run: leaving, aborting or skipping the Z offset step decides what "
                 "the heater step does",
                 "[ui_integration][zoffset][zoffset_run]") {
    using namespace helix::calibration;
    enum class Exit { Leave, Abort, Skip };
    struct Row {
        const char* name;
        Exit exit;
        const char* answer; // nullptr: nothing is asked
    };
    const Row row = GENERATE(values<Row>({
        {"leave, stop", Exit::Leave, "btn_secondary"},
        {"leave, continue", Exit::Leave, "btn_primary"},
        {"abort, stop", Exit::Abort, "btn_secondary"},
        {"abort, continue", Exit::Abort, "btn_primary"},
        {"skip", Exit::Skip, nullptr},
    }));
    INFO(row.name);
    RunOptions options;
    options.zoffset_warm_bed = row.exit == Exit::Abort;
    CalibrationRun run(api, zoffset_then_heaters(options), nullptr);
    client.clear_gcode_script_history();
    run.start();
    settle();
    REQUIRE(panel.get_root() != nullptr);

    if (row.exit == Exit::Leave) {
        NavigationManager::instance().go_back();
    } else if (row.exit == Exit::Abort) {
        REQUIRE(panel.get_state() == ZOffsetCalibrationPanel::State::WARMING);
        lv_xml_get_event_cb(nullptr, "on_zoffset_abort_clicked")(nullptr);
        // The warm-up is canceled, and the intro stays hidden while the panel leaves.
        CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::IDLE);
        REQUIRE(panel.get_root() != nullptr);
        CHECK(hidden("state_idle"));
    } else {
        lv_event_cb_t on_skip = lv_xml_get_event_cb(nullptr, "on_zoffset_skip_clicked");
        REQUIRE(on_skip != nullptr);
        on_skip(nullptr);
    }
    settle();
    if (row.exit == Exit::Abort) {
        CHECK(client.last_send_script() == "M140 S0");
    }
    if (row.answer) {
        REQUIRE(Modal::get_top() != nullptr);
        CHECK(run.entries()[1].status == StepStatus::Pending);
        CHECK_FALSE(sent_any(client.gcode_script_history(), "PID_CALIBRATE"));
        helix::test::answer_top_modal(row.answer);
        settle();
    } else {
        CHECK(Modal::get_top() == nullptr);
    }
    if (row.answer && std::string(row.answer) == "btn_secondary") {
        CHECK(run.phase() == RunPhase::Results);
        CHECK(run.entries()[1].status == StepStatus::NotRun);
        CHECK_FALSE(sent_any(client.gcode_script_history(), "PID_CALIBRATE"));
    } else {
        CHECK(run.entries()[0].status == StepStatus::Skipped);
        CHECK(run.entries()[1].status == StepStatus::Running);
        run.stop();
        settle();
    }
}

TEST_CASE_METHOD(ZOffsetRunFixture,
                 "Calibration run: Warm the bed first heats as the screen's Warm Bed does",
                 "[ui_integration][zoffset][zoffset_run]") {
    using namespace helix::calibration;
    // What the standalone screen's Warm Bed sends.
    panel.init_subjects();
    panel.set_api(&api);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 1);
    client.clear_gcode_script_history();
    lv_xml_get_event_cb(nullptr, "on_zoffset_start_clicked")(nullptr);
    REQUIRE(panel.get_state() == ZOffsetCalibrationPanel::State::WARMING);
    REQUIRE_FALSE(client.gcode_script_history().empty());
    const std::string warm = client.gcode_script_history().front();
    REQUIRE(warm.rfind("M140 S", 0) == 0);
    lv_event_cb_t retry = lv_xml_get_event_cb(nullptr, "on_zoffset_retry_clicked");
    REQUIRE(retry != nullptr);
    retry(nullptr);
    // The run follows its own option, not the screen's switch.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 0);
    settle();
    client.clear_gcode_script_history();

    SECTION("on: the same bed heat, then the warm-up before probing") {
        RunOptions options;
        options.zoffset_warm_bed = true;
        CalibrationRun run(api, zoffset_then_heaters(options), nullptr);
        run.start();
        settle();
        REQUIRE_FALSE(client.gcode_script_history().empty());
        CHECK(client.gcode_script_history().front() == warm);
        CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::WARMING);
        CHECK_FALSE(sent_any(client.gcode_script_history(), "PROBE_CALIBRATE"));
        run.stop();
        settle();
    }
    SECTION("off: no bed heat, straight to probing") {
        lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 1);
        CalibrationRun run(api, zoffset_then_heaters(RunOptions{}), nullptr);
        run.start();
        settle();
        CHECK_FALSE(sent_bed_heat(client.gcode_script_history()));
        // The step probes at once, without the screen's intro.
        CHECK(sent_any(client.gcode_script_history(), "PROBE_CALIBRATE"));
        CHECK(panel.get_state() != ZOffsetCalibrationPanel::State::IDLE);
        CHECK(hidden("state_idle"));
        run.stop();
        settle();
        lv_subject_set_int(lv_xml_get_subject(nullptr, "zoffset_warm_bed"), 0);
    }
}

TEST_CASE_METHOD(ZOffsetRunFixture,
                 "Calibration: on its own the Z offset screen opens on its intro",
                 "[ui_integration][zoffset][zoffset_run]") {
    panel.init_subjects();
    panel.set_api(&api);
    client.clear_gcode_script_history();
    REQUIRE(panel.show(lv_screen_active()));
    settle();
    REQUIRE(panel.get_root() != nullptr);
    CHECK(panel.get_state() == ZOffsetCalibrationPanel::State::IDLE);
    CHECK_FALSE(hidden("state_idle"));
    CHECK_FALSE(hidden("btn_start"));
    CHECK(client.gcode_script_history().empty());
}

TEST_CASE_METHOD(ZOffsetRunFixture,
                 "Calibration run: tuned heaters start unticked, and the bed is the owner's "
                 "choice unless it has no tuning",
                 "[ui_integration][calibration_run]") {
    enum class Config { AllTuned, BedUntuned, NozzleUntuned, ActiveExtruderUntuned };
    const Config config = GENERATE(Config::AllTuned, Config::BedUntuned, Config::NozzleUntuned,
                                   Config::ActiveExtruderUntuned);
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"probe", "heater_bed", "extruder", "extruder1"}));
    const json pid = {{"control", "pid"}, {"pid_kp", 22.0}, {"pid_ki", 1.0}, {"pid_kd", 100.0}};
    json settings = {{"extruder", pid}, {"heater_bed", pid}};
    if (config == Config::BedUntuned) {
        settings.erase("heater_bed");
    } else if (config == Config::NozzleUntuned) {
        settings.erase("extruder");
    }
    hw.parse_calibration_in_config(settings);
    state().set_hardware(hw);
    if (config == Config::ActiveExtruderUntuned) {
        // The second tool is active, and only the first is tuned.
        state().temperature_state().init_extruders(hw.heaters());
        state().temperature_state().set_active_extruder("extruder1");
        REQUIRE(state().temperature_state().active_extruder_name() == "extruder1");
    }
    auto& overlay = helix::ui::get_calibration_run_overlay();
    overlay.open();
    settle();
    REQUIRE(overlay.get_root() != nullptr);
    lv_obj_t* chip = lv_obj_find_by_name(overlay.get_root(), "cal_run_heaters_bed");
    REQUIRE(chip != nullptr);
    const auto subject = [](const char* name) {
        lv_subject_t* found = lv_xml_get_subject(nullptr, name);
        REQUIRE(found != nullptr);
        return found;
    };
    lv_subject_t* bed = subject("cal_run_heaters_bed");
    lv_subject_t* picked = subject("cal_run_picked_heaters");
    lv_subject_t* locked = subject("cal_run_locked_heaters");
    lv_subject_t* summary = subject("cal_run_pick_summary");

    switch (config) {
    case Config::AllTuned: {
        CHECK(lv_subject_get_int(picked) == 0);
        CHECK(lv_subject_get_int(locked) == 0);
        CHECK(lv_obj_is_hidden(chip));
        overlay.toggle_pick("heaters");
        settle();
        REQUIRE(lv_subject_get_int(picked) == 1);
        CHECK_FALSE(lv_obj_is_hidden(chip));
        CHECK(lv_subject_get_int(bed) == 0);
        CHECK_FALSE(lv_obj_has_state(chip, LV_STATE_DISABLED));
        const std::string nozzle_only = lv_subject_get_string(summary);
        overlay.toggle_heaters_bed();
        settle();
        CHECK(lv_subject_get_int(bed) == 1);
        CHECK_FALSE(lv_obj_has_state(chip, LV_STATE_DISABLED));
        CHECK(std::string(lv_subject_get_string(summary)) != nozzle_only);
        overlay.toggle_heaters_bed();
        settle();
        CHECK(lv_subject_get_int(bed) == 0);
        CHECK(std::string(lv_subject_get_string(summary)) == nozzle_only);
        break;
    }
    case Config::BedUntuned:
        // Heaters is ticked, and the bed stays in: its chip takes no taps.
        CHECK(lv_subject_get_int(picked) == 1);
        CHECK_FALSE(lv_obj_is_hidden(chip));
        CHECK(lv_subject_get_int(bed) == 2);
        CHECK(lv_obj_has_state(chip, LV_STATE_DISABLED));
        overlay.toggle_heaters_bed();
        settle();
        CHECK(lv_subject_get_int(bed) == 2);
        break;
    case Config::NozzleUntuned:
    case Config::ActiveExtruderUntuned:
        // The nozzle needs tuning; the tuned bed stays the owner's choice.
        CHECK(lv_subject_get_int(picked) == 1);
        CHECK_FALSE(lv_obj_is_hidden(chip));
        CHECK(lv_subject_get_int(bed) == 0);
        CHECK_FALSE(lv_obj_has_state(chip, LV_STATE_DISABLED));
        break;
    }

    // Warming the bed first is the owner's choice, offered only while Z offset is ticked.
    lv_obj_t* warm_chip = lv_obj_find_by_name(overlay.get_root(), "cal_run_zoffset_warm");
    REQUIRE(warm_chip != nullptr);
    lv_subject_t* warm = lv_xml_get_subject(nullptr, "cal_run_zoffset_warm");
    CHECK(lv_subject_get_int(warm) == 0);
    overlay.toggle_zoffset_warm_bed();
    settle();
    CHECK(lv_subject_get_int(warm) == 1);
    CHECK_FALSE(lv_obj_is_hidden(warm_chip));
    overlay.toggle_pick("z_offset");
    settle();
    CHECK(lv_obj_is_hidden(warm_chip));

    overlay.close();
    settle();
}
