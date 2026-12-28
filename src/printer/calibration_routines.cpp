// SPDX-License-Identifier: GPL-3.0-or-later

#include "calibration_routines.h"

#include "core/text_io.h"
#include "gcode_response_lines.h"
#include "hardware_object_table.h"
#include "json_utils.h"
#include "printer_discovery.h"
#include "tool_heaters.h"
#include "translation_loader.h"

#include <algorithm>
#include <cmath>
#include <string_view>

namespace helix::calibration {
namespace {

constexpr uint32_t kMinuteMs = 60 * 1000;
/// G28 on a large printer (IMoonrakerAPI::kHomingTimeoutMs).
constexpr uint32_t kHomingMs = 5 * kMinuteMs;

// clang-format off
const std::array<RoutineInfo, kRoutineCount> kInfos{{
    {"motor_calibration", TR_NOOP("Motor calibration"),
     TR_NOOP("Calibrates a motor the firmware reports as uncalibrated"),
     TR_NOOP("Run it when the printer asks for it, or to troubleshoot a motor."),
     {TR_NOOP("Switches the motors off"),
      TR_NOOP("Move the printhead to the middle and the bed to the bottom by hand"),
      TR_NOOP("Calibrates the motor"), nullptr},
     Tier::OnRequest, 5, false, true, false, kPrereqBedClear},
    {"extruder_calibration", TR_NOOP("Extruder motor calibration"),
     TR_NOOP("Calibrates the extruder motor's encoder and offset"), "",
     {TR_NOOP("Unload the filament"),
      TR_NOOP("Calibrates the extruder encoder"),
      TR_NOOP("Turn the printer off and back on"),
      TR_NOOP("Calibrates the extruder offset")},
     Tier::OnRequest, 5, false, true, true, kPrereqToolheadUnloaded},
    {"belt_tension", TR_NOOP("Belt tension"),
     TR_NOOP("Lets the printer's tensioners set the belts"), "",
     {TR_NOOP("Homes X and Y"),
      TR_NOOP("Each tensioner pulls its belt to the target"),
      TR_NOOP("Releases the motors"), nullptr},
     Tier::Recommended, 3, true, false, false, kPrereqBedClear},
    {"cutter", TR_NOOP("Cutter position"),
     TR_NOOP("Finds the filament cutter's position"), "",
     {TR_NOOP("Unload the filament"),
      TR_NOOP("Homes X and Y if needed"),
      TR_NOOP("The toolhead drives into the cutter to find its position"), nullptr},
     Tier::Recommended, 2, false, false, false, kPrereqBedClear | kPrereqToolheadUnloaded},
    {"probe_scan_calibration", TR_NOOP("Probe scan calibration"),
     TR_NOOP("Calibrates the scanning probe against the nozzle's Z zero"), "",
     {TR_NOOP("Homes the printer"),
      TR_NOOP("The nozzle probe finds Z zero"),
      TR_NOOP("The scanning probe calibrates against it and saves the result"), nullptr},
     Tier::Recommended, 5, false, false, false, kPrereqBedClear | kPrereqBuildPlate},
}};
// clang-format on

/// Takes the place of the catalog's own input shaper step on a printer whose
/// Provider::measures_shapers is set.
constexpr RoutineInfo kShaperInfo{
    "input_shaper",
    TR_NOOP("Input shaper"),
    TR_NOOP("Input shaping reduces vibration artifacts (ringing) in your prints."),
    TR_NOOP("It saves the result and restarts Klipper when it finishes."),
    {TR_NOOP("Homes the printer"), TR_NOOP("Shaking each axis through a frequency sweep"), nullptr,
     nullptr},
    Tier::Recommended,
    5,
    true,
    false,
    false,
    kPrereqBedClear};

bool has_object(const PrinterDiscovery& hw, std::string_view name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

bool has_object_with_prefix(const PrinterDiscovery& hw, std::string_view prefix) {
    const auto& objects = hw.printer_objects();
    return std::any_of(objects.begin(), objects.end(), [prefix](const std::string& name) {
        return std::string_view(name).substr(0, prefix.size()) == prefix;
    });
}

/// One firmware's version of one routine. `available` says whether this
/// printer's configuration has what the routine needs; `variants` builds its
/// ways to run on this printer.
struct RoutineRow {
    const char* id;
    bool (*available)(const PrinterDiscovery& hw);
    std::vector<RoutineVariant> (*variants)(const PrinterDiscovery& hw);
};

/// One firmware: how to recognize it, and the routines it offers.
struct Provider {
    const char* name;
    bool (*detect)(const PrinterDiscovery& hw);
    std::vector<RoutineRow> rows;
    /// See firmware_measures_shapers().
    bool measures_shapers = false;
};

// Kalico port of the Creality K2 (Jacob10383/k2-plus-custom-firmware)
//
// Sequences follow the port's calibration guide
// (https://jacob10383.github.io/k2-plus-custom-firmware/calibration/) and the
// extras that register each command:
// - extras/motor_control.py loads from [motor_control] and registers
//   MOTOR_CALIBRATE and CALIBRATE_CUT_POS as Python commands, so neither is a
//   gcode_macro. MOTOR_CALIBRATE AXIS=<axis> run once switches the motors off
//   and asks for the printhead in the middle and the bed at the bottom; the
//   same command again calibrates. AXIS=E is two-stage with filament
//   unloaded: STAGE=encoder, a power cycle, then STAGE=offset.
//   CALIBRATE_CUT_POS homes XY if needed, refuses with filament loaded, finds
//   the cutter hit and stores cut_pos_x under [box].
// - extras/belt_mdl.py loads one `[belt_mdl x]` / `[belt_mdl y]` section per
//   tensioner and registers BELT_TENSION_SET AXIS=X|Y, which homes X/Y, sweeps
//   the carriage to settle the belt, adjusts it and releases the motors.
//   macros.cfg wraps it: BELT_TENSION [AXES=XY] tensions each axis named.
// - extras/prtouch.py loads from [prtouch] and registers
//   PRTOUCH_SCAN_CALIBRATE, the mixed probe mode's probe calibration: it needs
//   X/Y homed (the guide runs G28 first) and a [cartographer] for the scan
//   model, and saves its result with SAVE_CONFIG RESTART=0 itself.
constexpr std::string_view kBeltModulePrefix = "belt_mdl ";
constexpr const char* kKalicoBeltMacro = "BELT_TENSION";
constexpr const char* kK2CutterCommand = "CALIBRATE_CUT_POS";

// motor_control.py#cmd_CALIBRATE_CUT_POS prints one line per 0.1 mm stroke
// from [box] pre_cut_cal_pos_x toward check_cut_pos_x_min, then its summary.
constexpr ProgressSource kK2CutterProgress{"Cut calibration: probing X=",
                                           "Cut calibration complete",
                                           "box",
                                           "pre_cut_cal_pos_x",
                                           "check_cut_pos_x_min",
                                           -5.0,
                                           -9.5};

bool kalico_k2_detect(const PrinterDiscovery& hw) {
    return hw.is_kalico() &&
           (has_object_with_prefix(hw, kBeltModulePrefix) || has_object(hw, "motor_control"));
}

/// A config section or object of the stepper kind named @p name.
bool has_stepper(const PrinterDiscovery& hw, std::string_view name) {
    const auto sections = hw.sections_of({hw::ObjectKind::Stepper});
    const auto& objects = hw.steppers();
    return std::find(sections.begin(), sections.end(), name) != sections.end() ||
           std::find(objects.begin(), objects.end(), name) != objects.end();
}

bool kalico_k2_has_motor_control(const PrinterDiscovery& hw) {
    return has_object(hw, "motor_control");
}

// MOTOR_CALIBRATE (motor_control.py#cmd_MOTOR_CALIBRATE) for an axis set it
// has not just asked about answers with respond_info "Calibration should be
// run with the printhead in the middle and the bed at the bottom. Run this
// command again after positioning the printer.", switches the motors off and
// remembers the axes (_kinematic_calibration_confirm_axes) until Klipper
// restarts. The same command again calibrates, answering "<axis>:
// calibrating...", the offset line and "MOTOR_CALIBRATE: completed axes=<axes>";
// a failed axis answers with "!!". The routine switches the motors off itself
// (M84) and has the owner position the machine first, so it sends the command
// once more at once when the firmware asks; a firmware already waiting (a
// first run from the console, or before this app restarted) then calibrates
// in the right place.
constexpr const char* kMotorWaitsReply =
    "Calibration should be run with the printhead in the middle and the bed at the bottom.";
RoutineVariant kalico_k2_motor_axis(const char* label, const char* command,
                                    const char* done_reply) {
    return {label,
            {routine_gcode("M84", TR_NOOP("Switching the motors off"), kMinuteMs),
             routine_prompt(RoutineArt::Hands,
                            TR_NOOP("Move the printhead to the middle and the bed to the bottom "
                                    "by hand."),
                            TR_NOOP("Calibrate")),
             routine_positioned_gcode(command, TR_NOOP("Calibrating the motor"), 10 * kMinuteMs,
                                      kMotorWaitsReply, done_reply)}};
}

std::vector<RoutineVariant> kalico_k2_motor_variants(const PrinterDiscovery& hw) {
    std::vector<RoutineVariant> out = {
        kalico_k2_motor_axis(TR_NOOP("X motor"), "MOTOR_CALIBRATE AXIS=X",
                             "MOTOR_CALIBRATE: completed axes=X"),
        kalico_k2_motor_axis(TR_NOOP("Y motor"), "MOTOR_CALIBRATE AXIS=Y",
                             "MOTOR_CALIBRATE: completed axes=Y"),
    };
    // Z and Z1 are the K2 Plus's two Z motors. The K2 Pro's single Z motor is
    // not one of these motors, so it takes X and Y only (the port's
    // command-reference and config-reference: [motor_control] motor_axes).
    if (has_stepper(hw, "stepper_z1")) {
        out.push_back(kalico_k2_motor_axis(TR_NOOP("Z motor"), "MOTOR_CALIBRATE AXIS=Z",
                                           "MOTOR_CALIBRATE: completed axes=Z"));
        out.push_back(kalico_k2_motor_axis(TR_NOOP("Z1 motor"), "MOTOR_CALIBRATE AXIS=Z1",
                                           "MOTOR_CALIBRATE: completed axes=Z1"));
    }
    return out;
}

std::vector<RoutineVariant> kalico_k2_extruder_variants(const PrinterDiscovery&) {
    return {{"",
             {routine_gcode("MOTOR_CALIBRATE AXIS=E STAGE=encoder",
                            TR_NOOP("Calibrating the extruder encoder"), 10 * kMinuteMs),
              routine_power_cycle(TR_NOOP("Turn the printer off, wait ten seconds, then turn "
                                          "it back on."),
                                  TR_NOOP("The printer is back. Continue with the offset stage."),
                                  TR_NOOP("Continue")),
              routine_gcode("MOTOR_CALIBRATE AXIS=E STAGE=offset",
                            TR_NOOP("Calibrating the extruder offset"), 10 * kMinuteMs)}}};
}

bool kalico_k2_has_belt_tensioners(const PrinterDiscovery& hw) {
    return has_object_with_prefix(hw, kBeltModulePrefix) && hw.has_macro(kKalicoBeltMacro);
}

std::vector<RoutineVariant> kalico_k2_belt_variants(const PrinterDiscovery&) {
    // Tensioning settles and adjusts each belt over many small moves.
    constexpr uint32_t kTimeout = 15 * kMinuteMs;
    constexpr const char* kPhase = TR_NOOP("Tensioning the belts");
    return {{TR_NOOP("Both belts"), {routine_gcode("BELT_TENSION", kPhase, kTimeout)}},
            {TR_NOOP("X belt"), {routine_gcode("BELT_TENSION AXES=X", kPhase, kTimeout)}},
            {TR_NOOP("Y belt"), {routine_gcode("BELT_TENSION AXES=Y", kPhase, kTimeout)}}};
}

bool kalico_k2_has_cutter_calibration(const PrinterDiscovery& hw) {
    return k2_cutter_calibration_available(hw);
}

std::vector<RoutineVariant> kalico_k2_cutter_variants(const PrinterDiscovery&) {
    // The search steps the toolhead 0.1 mm at a time.
    return {{"",
             {routine_gcode(kK2CutterCommand, TR_NOOP("Finding the cutter"), 5 * kMinuteMs,
                            &kK2CutterProgress)}}};
}

bool kalico_k2_has_probe_scan_calibration(const PrinterDiscovery& hw) {
    return has_object(hw, "prtouch") && has_object(hw, "cartographer");
}

std::vector<RoutineVariant> kalico_k2_probe_scan_variants(const PrinterDiscovery&) {
    return {{"",
             {routine_gcode("G28", TR_NOOP("Homing"), kHomingMs),
              routine_gcode("PRTOUCH_SCAN_CALIBRATE", TR_NOOP("Calibrating the probe"),
                            10 * kMinuteMs)}}};
}

// Sovol M1D (stock Macro.cfg, klippy/extras/resonance_tester.py)
//
// T0 and the docked nozzles ride separate X carriages, and [resonance_tester]
// accel_chip names T0's sensor whichever carriage moves. _INPUT_SHAPER homes, then
// mounts T0 and one docked nozzle in turn and runs SHAPER_CALIBRATE TOOL=T<n>
// CHIPS="lis2dw <extruder>" for each. TOOL= picks the keys the result is staged
// under: shaper_type_x for T0, shaper_type_x_flexible_extruder for T1-T6. Every tool
// change re-applies the mounted carriage's keys from the config Klipper loaded, so a
// result counts only after SAVE_CONFIG and its restart. INPUT_SHAPER is the same
// macro with SAVE_CONFIG at its end; the save is an action here, so its restart is
// told from an error.
constexpr const char* kM1dShaperMacro = "_INPUT_SHAPER";

bool m1d_has_shaper_macro(const PrinterDiscovery& hw) {
    return hw.has_macro(kM1dShaperMacro);
}

std::vector<RoutineVariant> m1d_shaper_variants(const PrinterDiscovery&) {
    return {{"",
             {routine_gcode(kM1dShaperMacro, TR_NOOP("Shaking each axis through a frequency sweep"),
                            15 * kMinuteMs),
              routine_save_config(TR_NOOP("Saving config... Klipper will restart."))}}};
}

const std::vector<Provider>& providers() {
    static const std::vector<Provider> kProviders = {
        {"Kalico K2 port",
         kalico_k2_detect,
         {
             {"motor_calibration", kalico_k2_has_motor_control, kalico_k2_motor_variants},
             {"extruder_calibration", kalico_k2_has_motor_control, kalico_k2_extruder_variants},
             {"belt_tension", kalico_k2_has_belt_tensioners, kalico_k2_belt_variants},
             {"cutter", kalico_k2_has_cutter_calibration, kalico_k2_cutter_variants},
             {"probe_scan_calibration", kalico_k2_has_probe_scan_calibration,
              kalico_k2_probe_scan_variants},
         }},
        {"Sovol M1D",
         tool_heaters::is_sovol_m1d,
         {{kShaperInfo.id, m1d_has_shaper_macro, m1d_shaper_variants}},
         /*measures_shapers=*/true},
    };
    return kProviders;
}

const Provider* resolve(const PrinterDiscovery& hw) {
    for (const auto& p : providers()) {
        if (p.detect(hw)) {
            return &p;
        }
    }
    return nullptr;
}

} // namespace

bool firmware_reply_is(std::string_view line, std::string_view reply) {
    if (reply.empty()) {
        return false;
    }
    line = strip_respond_info_prefix(line);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }
    return line == reply;
}

std::string firmware_reply_text(std::string_view line) {
    line = strip_respond_info_prefix(line);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }
    return std::string(line);
}

bool firmware_reply_begins(std::string_view line, std::string_view reply) {
    if (reply.empty()) {
        return false;
    }
    return strip_respond_info_prefix(line).substr(0, reply.size()) == reply;
}

namespace {
std::optional<double> config_number(const nlohmann::json& config, const char* section,
                                    const char* key) {
    const nlohmann::json* v = json_util::find_path(config, section, key);
    if (!v) {
        return std::nullopt;
    }
    if (v->is_number()) {
        return v->get<double>();
    }
    return v->is_string() ? text_io::parse_double(v->get_ref<const std::string&>()) : std::nullopt;
}
} // namespace

ProgressRange progress_range(const ProgressSource& source, const nlohmann::json& config) {
    return {config_number(config, source.section, source.start_key).value_or(source.start_fallback),
            config_number(config, source.section, source.end_key).value_or(source.end_fallback)};
}

std::optional<double> progress_fraction(const ProgressSource& source, std::string_view line,
                                        const ProgressRange& range) {
    if (firmware_reply_begins(line, source.done_prefix)) {
        return 1.0;
    }
    if (!firmware_reply_begins(line, source.prefix)) {
        return std::nullopt;
    }
    const double span = range.end - range.start;
    if (span == 0.0) {
        return std::nullopt;
    }
    const auto at = text_io::parse_leading<double>(
        strip_respond_info_prefix(line).substr(std::string_view(source.prefix).size()));
    if (!at || !std::isfinite(*at)) {
        return std::nullopt;
    }
    return std::clamp((*at - range.start) / span, 0.0, 1.0);
}

bool k2_cutter_calibration_available(const PrinterDiscovery& hw) {
    // Stock firmware defines CALIBRATE_CUT_POS as a gcode_macro; the Kalico
    // port registers it as a Python command from [motor_control], which no
    // macro list shows. Stock K2s publish motor_control and box as well, so
    // the objects mean the command only on Kalico.
    return hw.has_macro(kK2CutterCommand) ||
           (hw.is_kalico() && has_object(hw, "motor_control") && has_object(hw, "box"));
}

const std::array<RoutineInfo, kRoutineCount>& routine_infos() {
    return kInfos;
}

const RoutineInfo* routine_info(std::string_view id) {
    for (const auto& info : kInfos) {
        if (id == info.id) {
            return &info;
        }
    }
    return id == kShaperInfo.id ? &kShaperInfo : nullptr;
}

bool firmware_measures_shapers(const PrinterDiscovery& hw) {
    const Provider* provider = resolve(hw);
    return provider && provider->measures_shapers;
}

std::vector<Routine> available_routines(const PrinterDiscovery& hw) {
    std::vector<Routine> out;
    const Provider* provider = resolve(hw);
    if (!provider) {
        return out;
    }
    const auto add = [&](const RoutineInfo& info) {
        for (const auto& row : provider->rows) {
            if (info.id != std::string_view(row.id) || !row.available(hw)) {
                continue;
            }
            auto variants = row.variants(hw);
            if (!variants.empty()) {
                out.push_back({row.id, provider->name, std::move(variants)});
            }
            break;
        }
    };
    for (const auto& info : kInfos) {
        add(info);
    }
    add(kShaperInfo);
    return out;
}

std::vector<std::string> available_routine_ids(const PrinterDiscovery& hw) {
    std::vector<std::string> ids;
    for (auto& r : available_routines(hw)) {
        ids.push_back(std::move(r.id));
    }
    return ids;
}

std::optional<Routine> find_routine(const PrinterDiscovery& hw, std::string_view id) {
    for (auto& r : available_routines(hw)) {
        if (r.id == id) {
            return std::move(r);
        }
    }
    return std::nullopt;
}

} // namespace helix::calibration
