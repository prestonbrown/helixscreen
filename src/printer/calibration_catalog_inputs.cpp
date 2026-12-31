// SPDX-License-Identifier: GPL-3.0-or-later
#include "calibration_catalog_inputs.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "ams_tip_forming.h"
#include "app_globals.h"
#include "bed_mesh_probe_time.h"
#include "calibration_config_results.h"
#include "calibration_routines.h"
#include "i_moonraker_api.h"
#include "i_moonraker_sub_apis.h"
#include "moonraker_types.h"
#include "pid_calibrate_tolerance.h"
#include "printer_calibration_state.h"
#include "printer_capabilities_state.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "probe_sensor_manager.h"
#include "probe_touch_z.h"
#include "temperature_rules.h"
#include "thermal_rate_model.h"
#include "z_offset_calibration_approach.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "max_flow_test.h"
#include "print_area.h"
#include "skew_ring.h"
#include "test_cube_print.h"
#include "wall_speed_test.h"
#endif

namespace helix::calibration {

namespace {

/// The active probe's type, or STANDARD when the printer has none.
sensors::ProbeSensorType z_probe_type() {
    const auto probe = sensors::ProbeSensorManager::instance().active_probe();
    return probe ? probe->type : sensors::ProbeSensorType::STANDARD;
}

bool z_probe_scans() {
    return zoffset_cal::is_scanning_probe(z_probe_type());
}

int mesh_points_of(const BedMeshProfile* mesh) {
    return mesh ? mesh->x_count * mesh->y_count : 0;
}

} // namespace

int bed_mesh_probing_minutes(const BedMeshProfile* mesh) {
    return bed_mesh::probing_minutes(z_probe_scans(), mesh_points_of(mesh));
}

CatalogInputs catalog_inputs_from(const PrinterState& state) {
    const auto& caps = state.capabilities_state();
    const auto has = [&caps](Capability c) { return lv_subject_get_int(caps.subject(c)) != 0; };
    const auto& profile = state.profile_state();

    CatalogInputs in;
    in.has_probe = has(Capability::HasProbe);
#if !defined(HELIX_PLATFORM_ESP32)
    // The firmware's build leaves the load cell screen out.
    if (const int calibrated = state.calibration_state().load_cell_calibrated(); calibrated >= 0) {
        in.load_cell_calibrated = calibrated != 0;
    }
#endif
    in.has_bed_mesh = has(Capability::HasBedMesh);
    in.has_accelerometer = has(Capability::HasAccelerometer);
    in.routines = available_routine_ids(state.get_discovery());
    in.firmware_measures_shapers = firmware_measures_shapers(state.get_discovery());
    in.has_pa_cal = has(Capability::HasPaCal);
    in.has_tool_offset_cal = has(Capability::HasToolOffsetCal);
    in.has_screws_tilt = has(Capability::HasScrewsTilt);
    in.has_stepper_resonance_cal = has(Capability::HasStepperResonanceCal);
    in.supports_belt_compare = has(Capability::SupportsBeltCompare);
    in.supports_ripple_check = has(Capability::SupportsRippleCheck);
    in.hide_manual_z_calibration = has(Capability::HideManualZCalibration);
#if !defined(HELIX_PLATFORM_ESP32)
    // The firmware's build leaves both tuners out.
    if (AmsBackend* ams = AmsState::instance().get_backend()) {
        in.has_tip_forming_tuning = ams->as<ITipForming>() != nullptr;
    }
    in.has_extruder_drive = state.get_discovery().extruder_drive(
                                state.temperature_state().active_extruder_name()) != nullptr;
#endif
    in.z_offset_cal_refused = profile.z_offset_cal_refused();
    in.z_strategy = profile.z_offset_calibration_strategy();
    in.scanning_probe = z_probe_scans();
    if (IMoonrakerAPI* api = get_moonraker_api(); api && api->advanced().has_bed_mesh()) {
        in.mesh_points = mesh_points_of(api->advanced().get_active_bed_mesh());
    }
    const auto probe = z_probe_type();
    in.nozzle_contact_probe = sensors::probe_contacts_nozzle(probe);
    in.z_offset_console_only = zoffset_cal::console_calibration_only(
        zoffset_cal::run_strategy(in.z_strategy, probe), probe);
    const auto& hardware = state.get_discovery();
    in.probe_sets_nozzle_height =
        sensors::probe_sets_nozzle_height(probe) ||
        sensors::ProbeSensorManager::instance().z_probe_sets_z_by_touch() ||
        sensors::touch_z::firmware_touch_sets_z(hardware);
    const auto& controls = hardware.heater_controls_in_config();
    in.has_heated_bed = hardware.has_heater_bed();
    in.nozzle_tunable =
        hardware.pid_calibrate_allowed(state.temperature_state().active_extruder_name());
    in.bed_tunable = hardware.pid_calibrate_allowed("heater_bed");
#if !defined(HELIX_PLATFORM_ESP32)
    // The firmware ships neither the printed parts' toolpaths nor their screens.
    if (const auto area = helix::tuning::print_area_of(state)) {
        in.skew_ring_fits = helix::skew_ring::pick_ring(*area).has_value();
        in.test_cube_fits =
            helix::toolpath::fits(helix::test_cube::kModel, helix::test_cube::kSizeMm, *area);
        helix::tuning::GeneratedPrint print;
        print.area = *area;
        in.max_flow_test_fits =
            helix::flow_test::layout(print, helix::flow_test::flows_over({10.0, 20.0})).has_value();
        in.wall_speed_test_fits = helix::wall_test::fits(print);
    }
#endif
    in.nozzle_tuned = controls.count(state.temperature_state().active_extruder_name()) != 0;
    in.bed_tuned = controls.count("heater_bed") != 0;
    if (!profile.printer_type().empty()) {
        in.tier_overrides = tier_overrides_from(
            PrinterDetector::get_calibration_step_tiers(profile.printer_type()));
    }
    return in;
}

HeaterPricing price_heater(PrinterState& state, const std::string& heater, int target_c) {
    HeaterPricing p;
    p.bed = heater == "heater_bed";
    auto& temps = state.temperature_state();
    lv_subject_t* reading =
        p.bed ? temps.get_bed_temp_subject() : temps.get_extruder_temp_subject(heater);
    const float now_c =
        reading ? temperature_rules::deci_to_degrees_f(lv_subject_get_int(reading)) : 0.0f;
    auto& rates = ThermalRateManager::instance();
    p.heat_seconds = rates.estimate_heating_seconds(heater, now_c, static_cast<float>(target_c));
    p.climb_rate = rates.get_model(heater).climb_rate();
    const auto& hardware = state.get_discovery();
    const auto& controls = hardware.heater_controls_in_config();
    const auto control = controls.find(heater);
    p.mpc = control != controls.end() && control->second == "mpc";
    p.tolerance = helix::pid::calibrate_tolerance(hardware.pid_calibrate_takes_tolerance(), heater)
                      .has_value();
    return p;
}

std::vector<HeaterPricing> heater_pricing(PrinterState& state) {
    std::vector<HeaterPricing> out;
    const auto& hardware = state.get_discovery();
    const std::string nozzle = state.temperature_state().active_extruder_name();
    if (hardware.pid_calibrate_allowed(nozzle)) {
        out.push_back(price_heater(state, nozzle, kRunNozzleTempC));
    }
    if (hardware.has_heater_bed() && hardware.pid_calibrate_allowed("heater_bed")) {
        out.push_back(price_heater(state, "heater_bed", kRunBedTempC));
    }
    return out;
}

std::vector<StepInfo> current_printer_steps(PrinterState& state) {
    auto steps = applicable_steps(catalog_inputs_from(state));
    for (auto& s : steps) {
        if (s.kind == StepKind::Heaters) {
            price_heaters_step(s, heater_pricing(state));
        }
    }
    return steps;
}

} // namespace helix::calibration
