// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tuning_test_print.h"

#include "filament_database.h"
#include "gcode_wait_line.h"
#include "max_flow.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cmath>

namespace helix::tuning {

namespace {

/// Spellings slicers' start gcode passes temperatures to a start macro under,
/// most explicit first.
constexpr const char* kBedParams[] = {"BED_TEMP", "BED", "BED_TEMPERATURE", "BEDTEMP"};
constexpr const char* kNozzleParams[] = {
    "EXTRUDER_TEMP", "EXTRUDER", "HOTEND_TEMP",         "HOTEND",
    "NOZZLE_TEMP",   "NOZZLE",   "EXTRUDER_TEMPERATURE"};
/// Spellings a start macro reads the print's material under: what a material
/// Z offset or a vendor's per-material start sequence keys on.
constexpr const char* kMaterialParams[] = {"MATERIAL", "FILAMENT_TYPE"};
/// Spellings a start macro reads the chamber target under. A test print heats
/// no chamber, but a macro that reads one with no default fails without it;
/// one with a default keeps its own heat soak.
constexpr const char* kChamberParams[] = {"CHAMBER_TEMP", "CHAMBER", "CHAMBER_TEMPERATURE"};

/// Whether @p material can travel as a gcode parameter value: Klipper splits
/// parameters on whitespace and cuts a line at '#' or ';'.
bool material_is_param_safe(std::string_view material) {
    return !material.empty() && std::all_of(material.begin(), material.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '+' ||
               c == '.';
    });
}

/// The first of @p names the macro reads; with @p only_without_default, the
/// first it reads with no |default.
template <size_t N>
std::string first_known(const std::vector<MacroParam>& params, const char* const (&names)[N],
                        bool only_without_default = false) {
    for (const char* name : names) {
        auto it = std::find_if(params.begin(), params.end(),
                               [name](const MacroParam& p) { return p.name == name; });
        if (it != params.end() && !(only_without_default && !it->default_value.empty())) {
            return name;
        }
    }
    return {};
}

} // namespace

bool is_tuner_print(std::string_view filename) {
    return filename == kFirmwarePaTowerPrintName ||
           filename.find(kPaTowerFile) != std::string_view::npos ||
           filename.find(kFirstLayerCoachFilePrefix) != std::string_view::npos ||
           filename.find(kSkewRingFilePrefix) != std::string_view::npos;
}

MachineMacros pick_machine_macros(const std::vector<std::string>& start_candidates,
                                  const std::vector<std::string>& end_candidates,
                                  const MacroParamsLookup& params_of) {
    MachineMacros m;
    if (!params_of) {
        return m;
    }
    for (const auto& name : start_candidates) {
        if (auto params = params_of(name)) {
            m.start = name;
            m.start_bed_param = first_known(*params, kBedParams);
            m.start_nozzle_param = first_known(*params, kNozzleParams);
            m.start_material_param = first_known(*params, kMaterialParams);
            m.start_chamber_param =
                first_known(*params, kChamberParams, /*only_without_default=*/true);
            break;
        }
    }
    for (const auto& name : end_candidates) {
        if (params_of(name)) {
            m.end = name;
            break;
        }
    }
    return m;
}

std::string start_macro_call(const MachineMacros& m, int bed_temp, int nozzle_temp,
                             std::string_view material) {
    if (m.start.empty()) {
        return {};
    }
    std::string call = m.start;
    if (!m.start_bed_param.empty()) {
        call += fmt::format(" {}={}", m.start_bed_param, bed_temp);
    }
    if (!m.start_nozzle_param.empty()) {
        call += fmt::format(" {}={}", m.start_nozzle_param, nozzle_temp);
    }
    if (!m.start_chamber_param.empty()) {
        call += fmt::format(" {}=0", m.start_chamber_param);
    }
    if (!m.start_material_param.empty() && material_is_param_safe(material)) {
        call += fmt::format(" {}={}", m.start_material_param, material);
    }
    return call;
}

std::optional<PrintArea> printable_area(const AreaSources& src) {
    if (!src.has_axes) {
        return std::nullopt;
    }
    PrintArea a{src.axis_x_min, src.axis_x_max, src.axis_y_min, src.axis_y_max};
    if (src.round_bed) {
        // The axes bound the reachable circle; the square inscribed in it is
        // reachable everywhere, corners included.
        const float cx = (a.x_min + a.x_max) / 2.0f;
        const float cy = (a.y_min + a.y_max) / 2.0f;
        const float r = std::min(a.x_max - a.x_min, a.y_max - a.y_min) / 2.0f;
        const float half = r / std::sqrt(2.0f);
        return PrintArea{cx - half, cx + half, cy - half, cy + half};
    }
    if (src.has_plate) {
        a.x_min = std::max(a.x_min, src.plate_x_min);
        a.x_max = std::min(a.x_max, src.plate_x_max);
        a.y_min = std::max(a.y_min, src.plate_y_min);
        a.y_max = std::min(a.y_max, src.plate_y_max);
    }
    if (a.x_max <= a.x_min || a.y_max <= a.y_min) {
        return std::nullopt;
    }
    return a;
}

int fan_percent_for(const std::string& material) {
    const auto known = filament::find_material(material);
    return known && known->needs_enclosure() ? 20 : 100;
}

std::vector<std::string> machine_ready_lines(const MachineSetup& m) {
    std::vector<std::string> out;
    const std::string start_call =
        start_macro_call(m.macros, m.bed_temp, m.nozzle_temp, m.material);
    const bool macro_heats =
        !m.macros.start_bed_param.empty() && !m.macros.start_nozzle_param.empty();
    // The test's extruder is heated by name: a T parameter on M104/M109 is
    // an error where tools are lanes, and on a changer it targets a tool, not
    // a heater.
    const std::string heat_nozzle =
        fmt::format("SET_HEATER_TEMPERATURE HEATER={} TARGET={}", m.heater, m.nozzle_temp);
    out.emplace_back("G90");
    if (start_call.empty() || !macro_heats) {
        // Nothing will heat the machine for us, or the macro takes no
        // temperatures: start heating now. A macro that does take them is left
        // to its own order, which often probes with a cool nozzle.
        if (m.heated_bed) {
            out.push_back(fmt::format("M140 S{}", m.bed_temp));
        }
        out.push_back(heat_nozzle);
    }
    if (start_call.empty()) {
        out.emplace_back("G28");
    } else {
        out.push_back(start_call);
        out.emplace_back("G90");
    }
    out.emplace_back("M83");
    if (m.heated_bed) {
        // Not M190: it also waits for a bed the start macro overshot to cool, minutes in which the
        // plate moves away from the height the macro measured.
        out.push_back(fmt::format("M140 S{}", m.bed_temp));
        out.push_back(heat_wait_line("heater_bed", m.bed_temp));
    }
    out.push_back(heat_nozzle);
    // Hot before any tool change: a toolchange purges or wipes.
    out.push_back(heat_wait_line(m.heater, m.nozzle_temp));
    if (!m.select_head_gcode.empty()) {
        out.push_back(m.select_head_gcode);
        out.push_back(heat_wait_line(m.heater, m.nozzle_temp));
    }
    return out;
}

std::vector<std::string> machine_finish_lines(const MachineSetup& m, JobEnd end) {
    std::vector<std::string> out;
    const bool completed = end == JobEnd::Completed;
    if (completed) {
        if (!m.macros.end.empty()) {
            out.push_back(m.macros.end);
        } else {
            out.emplace_back("G91");
            out.emplace_back("G1 Z10 F600");
            out.emplace_back("G90");
        }
    }
    // Cool down even after an end macro: not every one turns everything off.
    out.push_back(fmt::format("SET_HEATER_TEMPERATURE HEATER={} TARGET=0", m.heater));
    out.emplace_back("M140 S0");
    if (completed) {
        // The motors stay on, for the end macro or the idle timeout to turn off: without
        // them a heavy bed slides down, with the print on it.
        out.emplace_back("M107");
    }
    return out;
}

double line_width_mm(float nozzle_diameter_mm) {
    return nozzle_diameter_mm * 1.125;
}

double e_per_mm(double w, double h, double filament_diameter_mm) {
    const double r = filament_diameter_mm / 2.0;
    return (w * h) / (M_PI * r * r);
}

double move_seconds(double length_mm, double speed_mm_s) {
    return length_mm / std::max(1.0, speed_mm_s);
}

bool hold_speed_to_flow(float& speed_mm_s, float max_flow_mm3_s, float layer_mm,
                        float line_width_mm) {
    if (max_flow_mm3_s <= 0.0f) {
        return false;
    }
    const float most = max_flow::whole_speed_for_flow(max_flow_mm3_s, layer_mm, line_width_mm);
    if (most >= 1.0f && speed_mm_s > most) {
        speed_mm_s = most;
        return true;
    }
    return false;
}

std::vector<std::string> prime_line_lines(const PrintArea& bed, float first_layer_mm,
                                          double line_width_mm, float filament_diameter_mm,
                                          float max_flow_mm3_s) {
    const double travel_f = 150.0 * 60.0;
    const double cx = (bed.x_min + bed.x_max) / 2.0;
    const double prime_x0 = std::max<double>(bed.x_min + 10.0, cx - 40.0);
    const double prime_y = bed.y_min + 5.0;
    const double prime_len = 60.0;
    const double prime_width = line_width_mm * kPrimeWidthFactor;
    const double prime_epm = e_per_mm(prime_width, first_layer_mm, filament_diameter_mm);
    float prime_speed = kPrimeSpeedMmS;
    hold_speed_to_flow(prime_speed, max_flow_mm3_s, first_layer_mm,
                       static_cast<float>(prime_width));
    return {
        "G1 Z5 F600",
        fmt::format("G1 X{:.3f} Y{:.3f} F{:.0f}", prime_x0, prime_y, travel_f),
        fmt::format("G1 Z{:.3f} F600", first_layer_mm),
        fmt::format("G1 X{:.3f} E{:.5f} F{:.0f}", prime_x0 + prime_len, prime_len * prime_epm,
                    prime_speed * 60.0),
        fmt::format("G1 E-{} F2100", kPrimeRetractMm),
        fmt::format("G1 Z{:.3f} F600", first_layer_mm + 0.4),
    };
}

} // namespace helix::tuning
