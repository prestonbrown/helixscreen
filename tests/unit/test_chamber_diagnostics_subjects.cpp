// SPDX-License-Identifier: GPL-3.0-or-later
//
// Backend status frames flow into the chamber diagnostics subjects, and set_hardware gates
// which surfaces a printer has.
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/sensors_forget.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "chamber_heater_assignment.h"
#include "chamber_heater_backend.h"
#include "core/temp_unit_subject.h"
#include "core/update_queue.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"

#include <lvgl.h>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Capability;
using helix::PrinterCapabilitiesState;
using helix::PrinterTemperatureState;

namespace {

/// Nominal faulted dragonbreath frame (live schema, issue #1290): latched
/// fault with reason, PTC element temp at 106.2°C, filter fan purging at
/// 100%, mode "off" (not externally controlled — heater inactive).
nlohmann::json faulted_diagnostics_status() {
    return nlohmann::json::parse(R"({
      "heater_generic dragonbreath": {"temperature": 25.5, "target": 30.0},
      "dragonbreath": {"fault": true, "inhibited": false, "fault_reason": "ptc_overtemp",
        "ptc_temp": 106.2, "fan_percent": 100, "fan_reason": "purge",
        "mode": "off", "source": "device", "lease_owned": false},
      "output_pin dragonbreath_filter": {"value": 1.0}})");
}

/// LVGL up and a temperature state with its subjects initialized.
struct ChamberTemps : LVGLTestFixture {
    PrinterTemperatureState ts;
    ChamberTemps() {
        ts.init_subjects(false);
    }
};

} // namespace

TEST_CASE_METHOD(ChamberTemps, "dragonbreath status drives diagnostics subjects",
                 "[chamber][subjects]") {
    ts.set_chamber_heater_name("heater_generic dragonbreath");
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");

    ts.update_from_status(faulted_diagnostics_status());

    CHECK(lv_subject_get_int(ts.get_chamber_heater_fault_subject()) == 1);
    CHECK(lv_subject_get_int(ts.get_chamber_heater_inhibited_subject()) == 0);
    // The UI-facing subject carries the TRANSLATED phrase for the classified
    // kind; the vendor code ("ptc_overtemp") is log-only and has no subject.
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_heater_fault_reason_text_subject())) ==
          std::string(lv_tr("Heater over-temperature")));
    // 106.2°C → canonical decimal-drop rule (whole degrees at/above 100)
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_heater_element_temp_text_subject())) ==
          "106°C");
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_filter_fan_percent_text_subject())) ==
          "100%");
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == 1);
    // Capabilities are set by PrinterState::set_hardware in production; unit-level here:
    CHECK(ts.chamber_diagnostics_object() == "dragonbreath");

    // A °C/°F switch reformats the element reading; a re-initialised state has none to show.
    auto element = [this] {
        return std::string(
            lv_subject_get_string(ts.get_chamber_heater_element_temp_text_subject()));
    };
    auto show = [](helix::units::TempUnit unit) {
        helix::units::set_display_temp_unit(unit);
        helix::units::publish_temp_unit();
        helix::ui::UpdateQueue::instance().drain();
    };
    show(helix::units::TempUnit::Fahrenheit);
    CHECK(element() == "223°F");
    ts.deinit_subjects();
    ts.init_subjects(false);
    const std::string fresh = element();
    show(helix::units::TempUnit::Celsius);
    CHECK(element() == fresh);
}

TEST_CASE_METHOD(ChamberTemps, "fault reason kinds map to translated phrases at the subject border",
                 "[chamber][subjects]") {
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");

    auto fault_with_reason = [this](const char* reason) {
        ts.update_from_status(
            {{"dragonbreath", {{"fault", true}, {"fault_reason", reason}, {"ptc_temp", 24.9}}}});
    };
    auto text = [this]() {
        return std::string(
            lv_subject_get_string(ts.get_chamber_heater_fault_reason_text_subject()));
    };

    fault_with_reason("ptc_sensor_fault");
    CHECK(text() == std::string(lv_tr("Heater sensor fault")));

    fault_with_reason("comms_timeout");
    CHECK(text() == std::string(lv_tr("Heater connection lost")));

    fault_with_reason("mystery_code");
    CHECK(text() == std::string(lv_tr("Heater fault")));

    // Reason clears -> empty phrase.
    ts.update_from_status(
        {{"dragonbreath", {{"fault", false}, {"fault_reason", nullptr}, {"ptc_temp", 24.9}}}});
    CHECK(text().empty());
}

// Moonraker status updates are deltas: an absent object or field is no report and keeps the
// last value, while an explicit false or null is the device answering.
TEST_CASE_METHOD(ChamberTemps, "delta frames change only the diagnostics they carry",
                 "[chamber][subjects][1290]") {
    ts.set_chamber_heater_name("heater_generic dragonbreath");
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");
    struct Row {
        const char* name;
        const char* frame;
        int fault;
        const char* reason; // untranslated; empty: no text
        const char* element;
        const char* fan;
        int fan_on;
    };
    const char* const hot = "Heater over-temperature";
    const Row rows[] = {
        {"fault latches",
         R"({"dragonbreath": {"fault": true, "inhibited": true, "fault_reason": "ptc_overtemp",
             "ptc_temp": 80.0, "fan_percent": 100, "fan_reason": "thermal_purge",
             "mode": "off", "source": "device", "lease_owned": false},
             "output_pin dragonbreath_filter": {"value": 1.0}})",
         1, hot, "80.0°C", "100%", 1},
        {"heater-only frame", R"({"heater_generic dragonbreath": {"temperature": 26.1}})", 1, hot,
         "80.0°C", "100%", 1},
        {"ptc_temp only", R"({"dragonbreath": {"ptc_temp": 81.0}})", 1, hot, "81.0°C", "100%", 1},
        {"reason answered null", R"({"dragonbreath": {"fault": true, "fault_reason": null}})", 1,
         "", "81.0°C", "100%", 1},
        {"fan stops, no ptc_temp", R"({"dragonbreath": {"fan_percent": 0}})", 1, "", "81.0°C", "0%",
         0},
        {"fan starts", R"({"dragonbreath": {"fan_percent": 100}})", 1, "", "81.0°C", "100%", 1},
        // The vendor protocol_error string reaches no UI subject.
        {"protocol_error", R"({"dragonbreath": {"protocol_error": "frame_crc"}})", 1, "", "81.0°C",
         "100%", 1},
        {"fault answered false", R"({"dragonbreath": {"fault": false}})", 0, "", "81.0°C", "100%",
         1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ts.update_from_status(nlohmann::json::parse(row.frame));
        CHECK(lv_subject_get_int(ts.get_chamber_heater_fault_subject()) == row.fault);
        CHECK(lv_subject_get_int(ts.get_chamber_heater_inhibited_subject()) == 1);
        CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);
        CHECK(
            std::string(lv_subject_get_string(ts.get_chamber_heater_fault_reason_text_subject())) ==
            (*row.reason ? lv_tr(row.reason) : ""));
        CHECK(std::string(lv_subject_get_string(
                  ts.get_chamber_heater_element_temp_text_subject())) == row.element);
        CHECK(std::string(lv_subject_get_string(
                  ts.get_chamber_filter_fan_percent_text_subject())) == row.fan);
        CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == row.fan_on);
        // Only the first frame says why the fan runs; the rest leave that answer standing.
        CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_device_driven_subject()) == 1);
    }
}

// The pin is a REQUEST; the device also runs the filter fan on its own while
// heating and while purging residual element heat (measured on the rig,
// issue #1290). The running-state subjects must follow the reported fan
// speed, not the pin, or the card shows "100%" beside a
// switch that is off.
TEST_CASE_METHOD(ChamberTemps, "device-driven filter fan keeps the switch on the reported speed",
                 "[chamber][subjects]") {
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");

    // Device heating at target with our pin still 0: the fan runs on the
    // device's own initiative.
    ts.update_from_status(nlohmann::json::parse(R"({
      "dragonbreath": {"fault": false, "inhibited": false, "ptc_temp": 41.0,
        "fan_percent": 100, "fan_reason": "heater",
        "mode": "power_on", "source": "klipper", "lease_owned": true},
      "output_pin dragonbreath_filter": {"value": 0.0}})"));

    CHECK(std::string(lv_subject_get_string(ts.get_chamber_filter_fan_percent_text_subject())) ==
          "100%");
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == 1);
    // The pin stays our request; the device-driven flag is what the card's
    // Device badge and toggle-disable bind.
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_requested_subject()) == 0);
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_device_driven_subject()) == 1);

    // The device reporting the fan stopped is what flips the running pair.
    ts.update_from_status(nlohmann::json::parse(R"({
      "dragonbreath": {"fault": false, "inhibited": false, "ptc_temp": 39.4,
        "fan_percent": 0, "fan_reason": "off",
        "mode": "off", "source": "klipper", "lease_owned": false},
      "output_pin dragonbreath_filter": {"value": 0.0}})"));
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == 0);
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_device_driven_subject()) == 0);
}

// An engaged connected:false is the appliance saying it is unreachable. An appliance drops one
// or two polls now and then and recovers, so the banner waits for a run of four.
TEST_CASE_METHOD(ChamberTemps, "chamber_heater_offline needs a run of connected:false reports",
                 "[chamber][subjects][1290]") {
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");
    struct Row {
        const char* frame;
        int offline;
    };
    const char* const down = R"({"dragonbreath": {"connected": false, "protocol_error": null}})";
    const char* const up = R"({"dragonbreath": {"connected": true}})";
    const Row rows[] = {
        {up, 0},
        // A two-report flap, then a lone one: recovery resets the run.
        {down, 0},
        {down, 0},
        {up, 0},
        {down, 0},
        {up, 0},
        {down, 0},
        {down, 0},
        {down, 0},
        {down, 1},
        // A delta without connected keeps the offline state.
        {R"({"dragonbreath": {"ptc_temp": 41.0}})", 1},
        {up, 0},
    };
    int step = 0;
    for (const auto& row : rows) {
        CAPTURE(step++, row.frame);
        ts.update_from_status(nlohmann::json::parse(row.frame));
        CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == row.offline);
    }
    CHECK(lv_subject_get_int(ts.get_chamber_heater_fault_subject()) == 0);
}

// A backend with no link report (a plain heater_generic chamber) must leave
// the offline subject at 0 forever, even when some other object in the frame
// carries connected: false — unknown is not offline.
TEST_CASE_METHOD(ChamberTemps, "a generic chamber heater never reports offline",
                 "[chamber][subjects][1290]") {
    ts.set_chamber_heater_name("heater_generic chamber");
    ts.set_chamber_diagnostics_source("generic", "", "");

    REQUIRE(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);

    ts.update_from_status({{"heater_generic chamber", {{"temperature", 24.2}, {"target", 0.0}}},
                           {"dragonbreath", {{"connected", false}}}});
    // The frame was processed — the heater branch landed its temperature —
    // yet no link report was read off the stray appliance-shaped object.
    CHECK(lv_subject_get_int(ts.get_chamber_temp_subject()) == 242);
    CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);
    CHECK(lv_subject_get_int(ts.get_chamber_heater_fault_subject()) == 0);
}

// The vendor protocol_error string dies at the subject border: the frame is
// parsed (its other fields land) and the error reaches no UI subject.
TEST_CASE_METHOD(ChamberTemps, "protocol_error never reaches a UI subject",
                 "[chamber][subjects][1290]") {
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");

    ts.update_from_status({{"dragonbreath",
                            {{"protocol_error", "frame_crc"},
                             {"connected", true},
                             {"ptc_temp", 24.9},
                             {"fan_percent", 0}}}});

    CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);
    CHECK(lv_subject_get_int(ts.get_chamber_heater_fault_subject()) == 0);
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_heater_fault_reason_text_subject()))
              .empty());
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_heater_element_temp_text_subject())) ==
          "24.9°C");
}

TEST_CASE_METHOD(ChamberTemps, "filter fan pin maps output_pin value to on/off",
                 "[chamber][subjects]") {
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");

    // Unknown until the first pin frame arrives.
    REQUIRE(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == -1);
    REQUIRE(lv_subject_get_int(ts.get_chamber_filter_fan_requested_subject()) == -1);

    // No diagnostics frames here: a backend with a pin but no reported speed
    // drives the running state from the pin.
    ts.update_from_status({{"output_pin dragonbreath_filter", {{"value", 0.0}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_requested_subject()) == 0);
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == 0);
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_device_driven_subject()) == 0);

    ts.update_from_status({{"output_pin dragonbreath_filter", {{"value", 1.0}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_requested_subject()) == 1);
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == 1);
}

TEST_CASE("chamber required_status_objects lists only non-empty surfaces", "[chamber][subjects]") {
    using helix::chamber::required_status_objects;

    auto both = required_status_objects("dragonbreath", "output_pin dragonbreath_filter");
    REQUIRE(both.size() == 2);
    CHECK(both[0] == "dragonbreath");
    CHECK(both[1] == "output_pin dragonbreath_filter");

    CHECK(required_status_objects("", "").empty());
    CHECK(required_status_objects("dragonbreath", "").size() == 1);
}

// set_hardware attaches the backend's surfaces only while the resolved chamber heater is
// discovery's own pick, and detaches them on a manual override. The stock Panda Breath publishes
// no fault, filtration speed or element temperature, so those readouts stay off.
TEST_CASE("set_hardware wires the chamber surfaces of the resolved backend",
          "[chamber][subjects][state][hardware][dryer][1290][1299]") {
    const std::vector<std::string> dragon = {"heater_generic dragonbreath",
                                             "heater_generic ptc_heater", "extruder", "heater_bed"};
    const std::vector<std::string> stock = {"heater_generic panda_breath", "panda_breath",
                                            "extruder", "heater_bed"};
    struct Row {
        std::vector<std::string> objects;
        const char* assignment;
        const char* heater;
        const char* diagnostics;
        int has_diagnostics, has_filter_fan, has_element_temp, has_dryer;
    };
    const Row rows[] = {
        {dragon, "auto", "heater_generic dragonbreath", "dragonbreath", 1, 1, 1, 0},
        {dragon, "heater_generic ptc_heater", "heater_generic ptc_heater", "", 0, 0, 0, 0},
        {dragon, "none", "", "", 0, 0, 0, 0},
        {stock, "auto", "heater_generic panda_breath", "panda_breath", 1, 0, 0, 1},
        {stock, "none", "", "", 0, 0, 0, 0},
    };
    const Row row = rows[GENERATE(range(0, 5))];
    CAPTURE(row.heater, row.assignment);

    helix::test::SensorsForget forget;
    lv_init_safe();
    helix::PrinterState& state = get_printer_state();
    helix::PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();
    settings.set_chamber_sensor_assignment("auto");
    settings.set_chamber_heater_assignment("auto");
    auto& ts = helix::PrinterStateTestAccess::get_temperature_state(state);
    auto& caps = helix::PrinterStateTestAccess::get_capabilities_state(state);
    auto has = [&caps](Capability c) { return lv_subject_get_int(caps.subject(c)); };

    // Every row starts from an attached dryer, so a row without one has to detach it.
    helix::PrinterDiscovery before;
    before.parse_objects(nlohmann::json(stock));
    state.set_hardware(before);
    REQUIRE(has(Capability::HasChamberDryer) == 1);

    settings.set_chamber_heater_assignment(row.assignment);
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json(row.objects));
    state.set_hardware(hw);

    CHECK(ts.chamber_heater_name() == row.heater);
    CHECK(ts.chamber_diagnostics_object() == row.diagnostics);
    CHECK(has(Capability::HasChamberHeaterDiagnostics) == row.has_diagnostics);
    CHECK(has(Capability::HasChamberFilterFan) == row.has_filter_fan);
    CHECK(has(Capability::HasChamberElementTemp) == row.has_element_temp);
    CHECK(has(Capability::HasChamberDryer) == row.has_dryer);

    // A dragonbreath frame through the full status path lands only where that backend is wired.
    const bool wired = std::string(row.diagnostics) == "dragonbreath";
    state.update_from_status(faulted_diagnostics_status());
    CHECK(lv_subject_get_int(ts.get_chamber_heater_fault_subject()) == (wired ? 1 : 0));
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_heater_element_temp_text_subject())) ==
          (wired ? "106°C" : "--"));
    CHECK(lv_subject_get_int(ts.get_chamber_filter_fan_on_subject()) == (wired ? 1 : -1));

    if (std::string(row.diagnostics) == "panda_breath") {
        // The appliance holding its own auto target while ours reads 0.
        state.update_from_status(nlohmann::json::parse(R"({
          "panda_breath": {"temperature": 23.0, "target": 0.0, "connected": true,
                           "work_mode": 1, "work_on": true, "device_target": 60.0,
                           "auto_enabled": true}})"));
        CHECK(lv_subject_get_int(ts.get_chamber_heater_externally_controlled_subject()) == 1);
        CHECK(lv_subject_get_int(ts.get_chamber_heater_fault_subject()) == 0);
        // The stock schema's own link field reaches the shared offline debounce.
        for (int i = 0; i < 4; ++i) {
            state.update_from_status({{"panda_breath", {{"connected", false}}}});
        }
        CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 1);
    }

    settings.set_chamber_heater_assignment("auto");
}

// externally_controlled is computed from mode + source + lease_owned, so it is
// an answer only when a frame carries all three. Its surface is informational:
// another controller driving the heater is not a fault.
TEST_CASE_METHOD(ChamberTemps, "externally-controlled reaches its subject only on a complete trio",
                 "[chamber][subjects][1290]") {
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");

    // Heating, and neither our lease nor a klipper source: somebody else.
    ts.update_from_status(nlohmann::json::parse(R"({
      "dragonbreath": {"ptc_temp": 55.0, "mode": "power_on", "source": "device",
                       "lease_owned": false}})"));
    REQUIRE(lv_subject_get_int(ts.get_chamber_heater_externally_controlled_subject()) == 1);

    // Same heat, driven through klipper: ours.
    ts.update_from_status(nlohmann::json::parse(R"({
      "dragonbreath": {"ptc_temp": 56.0, "mode": "power_on", "source": "klipper",
                       "lease_owned": true}})"));
    CHECK(lv_subject_get_int(ts.get_chamber_heater_externally_controlled_subject()) == 0);

    // Back to somebody else, then a delta carrying only part of the trio. A
    // partial trio is not a confident "no", so the subject holds.
    ts.update_from_status(nlohmann::json::parse(R"({
      "dragonbreath": {"ptc_temp": 57.0, "mode": "power_on", "source": "device",
                       "lease_owned": false}})"));
    REQUIRE(lv_subject_get_int(ts.get_chamber_heater_externally_controlled_subject()) == 1);

    ts.update_from_status(nlohmann::json::parse(R"({
      "dragonbreath": {"ptc_temp": 58.0, "mode": "power_on"}})"));
    CHECK(lv_subject_get_int(ts.get_chamber_heater_externally_controlled_subject()) == 1);
    // The delta was processed: the field it did carry landed.
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_heater_element_temp_text_subject())) ==
          "58.0°C");
}

// Measured on a U1: the appliance reports connected:false for exactly one poll
// roughly every twenty minutes and recovers on the next frame. Raising the
// banner on that would flash an alarm several times an hour for nothing.
TEST_CASE_METHOD(ChamberTemps, "a one-poll link flap never reaches the banner",
                 "[chamber][subjects][1290]") {
    ts.set_chamber_diagnostics_source("dragonbreath", "dragonbreath",
                                      "output_pin dragonbreath_filter");

    ts.update_from_status({{"dragonbreath", {{"connected", true}, {"ptc_temp", 30.0}}}});
    REQUIRE(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);

    // The flap, at the longest length measured on hardware (two reports).
    ts.update_from_status({{"dragonbreath", {{"connected", false}, {"ptc_temp", 30.05}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);
    ts.update_from_status({{"dragonbreath", {{"connected", false}, {"ptc_temp", 30.1}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);
    ts.update_from_status({{"dragonbreath", {{"connected", true}, {"ptc_temp", 30.2}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);

    // A recovered flap must not leave the run part-built: a later lone flap
    // still has to start from zero rather than tipping the banner over.
    ts.update_from_status({{"dragonbreath", {{"connected", false}, {"ptc_temp", 30.3}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);
    ts.update_from_status({{"dragonbreath", {{"connected", true}, {"ptc_temp", 30.4}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_heater_offline_subject()) == 0);

    // The frames landed, so this is not a test passing on a dropped payload.
    CHECK(std::string(lv_subject_get_string(ts.get_chamber_heater_element_temp_text_subject())) ==
          "30.4°C");
}

// The drying cycle reaches two subjects: whether it runs, and the readout the
// card shows. The readout pairs the live chamber temperature with the cycle's
// target, since an appliance alone often plateaus below it, and follows every
// frame; a delta that names only the countdown leaves the running flag alone,
// and the cycle ending clears both.
TEST_CASE_METHOD(ChamberTemps, "stock drying status drives the dryer subjects",
                 "[chamber][subjects][dryer][1299]") {
    ts.set_chamber_heater_name("heater_generic panda_breath");
    ts.set_chamber_diagnostics_source("panda_breath", "panda_breath", "");

    auto text = [this] {
        return std::string(lv_subject_get_string(ts.get_chamber_dryer_text_subject()));
    };
    const std::string left = lv_tr("left");
    CHECK(lv_subject_get_int(ts.get_chamber_dryer_active_subject()) == 0);

    // Started, before the appliance has reported a countdown.
    ts.update_from_status(nlohmann::json::parse(R"({
        "heater_generic panda_breath": {"temperature": 24.0, "target": 0.0},
        "panda_breath": {"work_mode": 3, "work_on": true, "filament_drying_active": true,
                         "filament_temp": 55, "filament_timer": 4, "remaining_seconds": 0}})"));
    CHECK(lv_subject_get_int(ts.get_chamber_dryer_active_subject()) == 1);
    CHECK(text() == "24/55°C");
    // The heater target stays 0; the chamber's setpoint is the cycle's.
    CHECK(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 550);

    // 3h 12m left, rounded up to the minute the way the countdown reads.
    ts.update_from_status(nlohmann::json{{"panda_breath", {{"remaining_seconds", 11481}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_dryer_active_subject()) == 1);
    CHECK(text() == "24/55°C \xC2\xB7 3:12 " + left);

    // A plateau below target is just a number: the chamber moving updates the
    // readout and nothing else changes.
    ts.update_from_status(nlohmann::json{{"heater_generic panda_breath", {{"temperature", 41.4}}}});
    CHECK(lv_subject_get_int(ts.get_chamber_dryer_active_subject()) == 1);
    CHECK(text() == "41/55°C \xC2\xB7 3:12 " + left);
    helix::units::set_display_temp_unit(helix::units::TempUnit::Fahrenheit);
    helix::units::publish_temp_unit();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(text() == "106/131°F \xC2\xB7 3:12 " + left);

    ts.update_from_status(nlohmann::json::parse(R"({"panda_breath": {
        "work_on": false, "filament_drying_active": false, "remaining_seconds": 0}})"));
    CHECK(lv_subject_get_int(ts.get_chamber_dryer_active_subject()) == 0);
    CHECK(text().empty());
    CHECK(lv_subject_get_int(ts.get_chamber_effective_target_subject()) == 0);
}
