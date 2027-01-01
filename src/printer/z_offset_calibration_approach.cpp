// SPDX-License-Identifier: GPL-3.0-or-later

#include "z_offset_calibration_approach.h"

#include "core/text_io.h"
#include "moonraker_types.h"
#include "motion_presets.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>

#include "hv/json.hpp"

namespace helix::zoffset_cal {

ToolGate reference_tool_gate(ZOffsetCalibrationStrategy strategy, std::optional<int> reference_tool,
                             int active_tool, bool reference_required) {
    if (strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED || !reference_tool ||
        active_tool == *reference_tool) {
        return ToolGate::Proceed;
    }
    return reference_required ? ToolGate::Refuse : ToolGate::ConfirmFirst;
}

ToolGate mounted_reference_gate(ZOffsetCalibrationStrategy strategy,
                                std::optional<int> reference_tool, const ToolState& tools,
                                bool reference_required) {
    return reference_tool_gate(strategy, reference_tool,
                               tools.offset_tool_for(tools.active_tool_index()),
                               reference_required);
}

bool is_scanning_probe(sensors::ProbeSensorType probe_type) {
    switch (probe_type) {
    case sensors::ProbeSensorType::CARTOGRAPHER:
    case sensors::ProbeSensorType::BEACON:
    case sensors::ProbeSensorType::EDDY_CURRENT:
    case sensors::ProbeSensorType::EDDY_NG:
        return true;
    default:
        return false;
    }
}

ZOffsetCalibrationStrategy run_strategy(ZOffsetCalibrationStrategy strategy,
                                        sensors::ProbeSensorType probe_type) {
    if (strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED && is_scanning_probe(probe_type)) {
        return ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    }
    return strategy;
}

bool console_calibration_only(ZOffsetCalibrationStrategy strategy,
                              sensors::ProbeSensorType probe_type) {
    // Eddy NG ignores the z_offset PROBE_CALIBRATE saves, and Klipper refuses to
    // start with that option in its section. Its own setup commands can fail
    // without raising an error, so no run here can tell whether they worked.
    return strategy == ZOffsetCalibrationStrategy::PROBE_CALIBRATE &&
           probe_type == sensors::ProbeSensorType::EDDY_NG;
}

bool stages_unreadable_z_offset(const nlohmann::json& pending_items) {
    if (!pending_items.is_object()) {
        return false;
    }
    for (const auto& [section, options] : pending_items.items()) {
        if (section.rfind("probe_eddy_ng", 0) == 0 && options.is_object() &&
            options.contains("z_offset")) {
            return true;
        }
    }
    return false;
}

bool z_offset_calibration_started(const std::vector<GcodeStoreEntry>& store) {
    // What may follow a calibration while its manual probe waits.
    static constexpr std::string_view kBesideTheProbe[] = {"TESTZ",
                                                           "ACCEPT",
                                                           "ABORT",
                                                           "M104",
                                                           "M105",
                                                           "M109",
                                                           "M140",
                                                           "M190",
                                                           "SET_HEATER_TEMPERATURE",
                                                           "TEMPERATURE_WAIT",
                                                           "M106",
                                                           "M107",
                                                           "G0",
                                                           "G1",
                                                           "G4",
                                                           "G28",
                                                           "G90",
                                                           "G91",
                                                           "M114",
                                                           "M400"};
    for (auto entry = store.rbegin(); entry != store.rend(); ++entry) {
        if (entry->type != "command") {
            continue;
        }
        std::string_view rest = entry->message;
        while (!rest.empty()) {
            const auto newline = rest.rfind('\n');
            std::string_view line =
                newline == std::string_view::npos ? rest : rest.substr(newline + 1);
            rest = rest.substr(0, newline == std::string_view::npos ? 0 : newline);
            line.remove_prefix(std::min(line.find_first_not_of(" \t\r"), line.size()));
            const std::string word =
                helix::text_io::to_upper(line.substr(0, line.find_first_of(" \t\r;")));
            const auto is = [&word](std::string_view command) { return command == word; };
            if (word.empty() ||
                std::any_of(std::begin(kBesideTheProbe), std::end(kBesideTheProbe), is)) {
                continue;
            }
            return std::any_of(kZOffsetCalibrateCommands.begin(), kZOffsetCalibrateCommands.end(),
                               is);
        }
    }
    return false;
}

CalibrationCommand calibration_command(ZOffsetCalibrationStrategy strategy,
                                       sensors::ProbeSensorType probe_type, std::string_view chip) {
    using Type = sensors::ProbeSensorType;
    switch (strategy) {
    case ZOffsetCalibrationStrategy::FIRMWARE_MANAGED:
        return {"", ReadingPoint::Nozzle};
    case ZOffsetCalibrationStrategy::ENDSTOP:
        return {std::string(kEndstopCalibrate), ReadingPoint::Nozzle};
    case ZOffsetCalibrationStrategy::PROBE_CALIBRATE:
        break;
    }
    if (console_calibration_only(strategy, probe_type)) {
        return {"", ReadingPoint::Nozzle};
    }
    switch (probe_type) {
    case Type::CARTOGRAPHER:
        return {std::string(kCartographerCalibrate), ReadingPoint::Nozzle};
    case Type::BEACON:
        return {std::string(kBeaconCalibrate), ReadingPoint::Nozzle};
    case Type::EDDY_CURRENT:
        return {fmt::format("{} CHIP={}", kEddyCalibrate, chip), ReadingPoint::Nozzle};
    default:
        return {std::string(kProbeCalibrate), ReadingPoint::Probe};
    }
}

namespace {

/// Keeps the approach lift strictly inside a short Z axis at one decimal.
constexpr double kZTopMarginMm = 0.1;

double clamp_to(double v, bool known, float lo, float hi) {
    if (!known || lo >= hi) {
        return v;
    }
    return std::clamp(v, lo + kGcodeEdgeMarginMm, hi - kGcodeEdgeMarginMm);
}

} // namespace

Approach calibration_approach(const ApproachInputs& in) {
    Approach out;
    if (!in.all_homed) {
        out.gcode = "G28\n";
    }

    const auto centre = motion_preset_target(MotionPreset::Center, in.plate, in.circular_bed);
    if (!centre || !centre->x || !centre->y) {
        return out;
    }

    double x = *centre->x;
    double y = *centre->y;
    if (in.point == ReadingPoint::Probe && in.probe_offset) {
        x -= in.probe_offset->x;
        y -= in.probe_offset->y;
    }
    const auto& t = in.gcode_travel;
    x = clamp_to(x, t.has_x, t.x_min, t.x_max);
    y = clamp_to(y, t.has_y, t.y_min, t.y_max);

    double z = kApproachZMm;
    if (t.has_z && t.z_max > t.z_min) {
        z = std::min(z, static_cast<double>(t.z_max) - kZTopMarginMm);
    }

    out.nozzle = AxisTarget{x, y, std::nullopt};
    out.gcode += fmt::format("G90\nG1 Z{:.1f} F600\nG1 X{:.1f} Y{:.1f} F6000\n", z, x, y);
    return out;
}

} // namespace helix::zoffset_cal
