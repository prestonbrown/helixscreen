// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tuning_test_print.h"

#include "core/text_io.h"
#include "filament_database.h"
#include "gcode_wait_line.h"
#include "klipper_extruder_naming.h"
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
    "EXTRUDER_TEMP", "EXTRUDER", "HOTEND_TEMP",          "HOTEND",
    "NOZZLE_TEMP",   "NOZZLE",   "EXTRUDER_TEMPERATURE", "TOOL_TEMP"};
/// Spellings a start macro reads the print's material under: what a material
/// Z offset or a vendor's per-material start sequence keys on.
constexpr const char* kMaterialParams[] = {"MATERIAL", "FILAMENT_TYPE"};
/// Spellings a start macro reads the chamber target under. A test print heats
/// no chamber, but a macro that reads one with no default fails without it;
/// one with a default keeps its own heat soak.
constexpr const char* kChamberParams[] = {"CHAMBER_TEMP", "CHAMBER", "CHAMBER_TEMPERATURE"};
/// Spellings a start macro reads the first tool under, besides the ones selects_tool()
/// recognizes by their default.
constexpr const char* kToolParams[] = {"INITIAL_TOOL", "INITIAL_EXTRUDER", "TOOL"};

/// Above every nozzle diameter and below every temperature.
constexpr double kLargestNozzleMm = 5.0;

constexpr const char* kPlaceholders[] = {"nozzle_temp", "bed_temp", "chamber_temp",
                                         "tool",        "material", "x_min",
                                         "x_max",       "y_min",    "y_max"};

/// Whether @p c can stand in a gcode parameter value: Klipper splits parameters on
/// whitespace and cuts a line at '#' or ';'.
bool is_param_safe(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '+' ||
           c == '.';
}

/// The part of @p material a gcode parameter can hold: "PLA Matte" is PLA.
std::string param_safe_prefix(const std::string& material) {
    return {material.begin(), std::find_if_not(material.begin(), material.end(), is_param_safe)};
}

template <size_t N> bool is_one_of(const std::string& name, const char* const (&names)[N]) {
    return std::any_of(std::begin(names), std::end(names),
                       [&name](const char* n) { return name == n; });
}

const MacroParam* find_param(const std::vector<MacroParam>& params, const char* name) {
    const auto it = std::find_if(params.begin(), params.end(),
                                 [name](const MacroParam& p) { return p.name == name; });
    return it == params.end() ? nullptr : &*it;
}

/// Whether @p param is read as the nozzle temperature: a name it goes by, except a NOZZLE
/// that defaults to a nozzle diameter, as in `params.NOZZLE|default(0.4)`.
bool is_nozzle_temp(const MacroParam& param) {
    if (param.name == "NOZZLE" && param.default_kind == MacroDefaultKind::Literal) {
        const auto value = text_io::parse_leading<double>(param.default_value);
        if (value && *value > 0.0 && *value < kLargestNozzleMm) {
            return false;
        }
    }
    return is_one_of(param.name, kNozzleParams);
}

/// Whether @p param is read as the first tool. TOOL with a default other than 0 is something
/// else, such as a temperature in `params.TOOL|default(210)`.
bool is_first_tool(const MacroParam& param) {
    return is_one_of(param.name, kToolParams) &&
           (param.name != "TOOL" || param.default_kind != MacroDefaultKind::Literal ||
            selects_tool(param));
}

/// EXTRUDER is a temperature in most start macros and the first tool in those that read
/// the temperature under another name.
bool extruder_is_tool(const std::vector<MacroParam>& params) {
    const MacroParam* extruder = find_param(params, "EXTRUDER");
    return extruder && selects_tool(*extruder) &&
           std::any_of(params.begin(), params.end(), [](const MacroParam& p) {
               return p.name != "EXTRUDER" && is_nozzle_temp(p);
           });
}

/// What the start call passes: the first spelling the macro reads of each thing it can be
/// told, and every other spelling it cannot do without.
std::vector<StartParam> fill_start_params(const std::vector<MacroParam>& params) {
    std::vector<StartParam> out;
    const auto fill = [&](const char* name, StartArg arg, bool& filled) {
        const MacroParam* p = find_param(params, name);
        if (p && (!filled || p->wanted)) {
            out.push_back({p->name, arg, p->required});
            filled = true;
        }
    };
    const bool tool_in_extruder = extruder_is_tool(params);
    bool bed = false, nozzle = false, chamber = false, material = false, tool = false;
    for (const char* name : kBedParams) {
        fill(name, StartArg::Bed, bed);
    }
    for (const char* name : kNozzleParams) {
        const MacroParam* p = find_param(params, name);
        if (p && is_nozzle_temp(*p) && !(tool_in_extruder && p->name == "EXTRUDER")) {
            fill(name, StartArg::Nozzle, nozzle);
        }
    }
    for (const char* name : kChamberParams) {
        const MacroParam* p = find_param(params, name);
        if (p && p->default_value.empty()) {
            fill(name, StartArg::Chamber, chamber);
        }
    }
    for (const char* name : kMaterialParams) {
        fill(name, StartArg::Material, material);
    }
    if (tool_in_extruder) {
        fill("EXTRUDER", StartArg::Tool, tool);
    }
    for (const char* name : kToolParams) {
        if (const MacroParam* p = find_param(params, name); p && is_first_tool(*p)) {
            fill(name, StartArg::Tool, tool);
        }
    }
    if (const MacroParam* t = find_param(params, "T"); t && selects_tool(*t)) {
        fill("T", StartArg::Tool, tool);
    }
    return out;
}

/// Notes the first parameter @p macro cannot run without that @p filled leaves out.
void note_unfilled(MachineMacros& m, const std::string& macro,
                   const std::vector<MacroParam>& params, const std::vector<StartParam>& filled) {
    for (const MacroParam& p : params) {
        const bool given = std::any_of(filled.begin(), filled.end(),
                                       [&p](const StartParam& f) { return f.name == p.name; });
        if (p.required && !given && m.unfilled_param.empty()) {
            m.unfilled_macro = macro;
            m.unfilled_param = p.name;
        }
    }
}

/// Calls @p on_name with each `{name}` of @p text and appends what it returns in its place.
template <typename Fn> std::string replace_placeholders(std::string_view text, Fn on_name) {
    std::string out;
    for (;;) {
        const size_t open = text.find('{');
        const size_t close = open == std::string_view::npos ? open : text.find('}', open);
        if (close == std::string_view::npos) {
            return out.append(text);
        }
        out.append(text.substr(0, open));
        out += on_name(text.substr(open + 1, close - open - 1));
        text.remove_prefix(close + 1);
    }
}

/// The lines of @p commands with every placeholder filled in. @p tool is the filament the
/// command is about.
std::vector<std::string> command_lines(const std::string& commands, const MachineSetup& m,
                                       int tool) {
    const std::string filled = replace_placeholders(commands, [&](std::string_view name) {
        if (name == "nozzle_temp") {
            return std::to_string(m.nozzle_temp);
        }
        if (name == "bed_temp") {
            return std::to_string(m.bed_temp);
        }
        if (name == "chamber_temp") {
            return std::string("0");
        }
        if (name == "tool") {
            return std::to_string(std::max(0, tool)); // DISPLAY_NUMBERING_OK: gcode
        }
        if (name == "material") {
            return param_safe_prefix(m.material);
        }
        const float edge = name == "x_min"   ? m.covers.x_min
                           : name == "x_max" ? m.covers.x_max
                           : name == "y_min" ? m.covers.y_min
                                             : m.covers.y_max;
        return fmt::format("{:.1f}", edge);
    });
    std::vector<std::string> out;
    std::string_view rest = filled;
    while (!rest.empty()) {
        const size_t end = std::min(rest.find('\n'), rest.size());
        if (const auto line = text_io::trim(rest.substr(0, end)); !line.empty()) {
            out.emplace_back(line);
        }
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    return out;
}

} // namespace

bool is_tuner_print(std::string_view filename) {
    return filename == kFirmwarePaTowerPrintName ||
           filename.find(kPaTowerFile) != std::string_view::npos ||
           filename.find(kFirstLayerCoachFilePrefix) != std::string_view::npos ||
           filename.find(kSkewRingFilePrefix) != std::string_view::npos ||
           filename.find(kMaxFlowTestFilePrefix) != std::string_view::npos ||
           filename.find(kWallSpeedTestFilePrefix) != std::string_view::npos ||
           filename.find(kPaPatternFilePrefix) != std::string_view::npos;
}

bool MachineMacros::start_takes(StartArg arg) const {
    return std::any_of(start_params.begin(), start_params.end(),
                       [arg](const StartParam& p) { return p.arg == arg; });
}

MachineMacros pick_machine_macros(const std::vector<std::string>& start_candidates,
                                  const std::vector<std::string>& end_candidates,
                                  const MacroParamsLookup& params_of) {
    MachineMacros m;
    if (!params_of) {
        return m;
    }
    for (const auto& name : start_candidates) {
        if (const auto params = params_of(name)) {
            m.start = name;
            m.start_params = fill_start_params(*params);
            note_unfilled(m, name, *params, m.start_params);
            break;
        }
    }
    for (const auto& name : end_candidates) {
        if (const auto params = params_of(name)) {
            m.end = name;
            note_unfilled(m, name, *params, {});
            break;
        }
    }
    return m;
}

MachineMacros choose_print_commands(const PrintCommands& entry,
                                    const std::vector<std::string>& start_candidates,
                                    const std::vector<std::string>& end_candidates,
                                    const MacroParamsLookup& params_of) {
    static const std::vector<std::string> kNone;
    MachineMacros m = pick_machine_macros(entry.start.empty() ? start_candidates : kNone,
                                          entry.end.empty() ? end_candidates : kNone, params_of);
    m.commands = entry;
    return m;
}

std::string unknown_placeholder(const PrintCommands& commands) {
    std::string unknown;
    for (const std::string* text : {&commands.start, &commands.filament_change, &commands.end}) {
        const std::string rest = replace_placeholders(*text, [&unknown](std::string_view name) {
            if (unknown.empty() && !is_one_of(std::string(name), kPlaceholders)) {
                unknown = fmt::format("{{{}}}", name);
            }
            return std::string();
        });
        // Only a brace that never closes is left.
        if (const size_t open = rest.find('{'); unknown.empty() && open != std::string::npos) {
            unknown = rest.substr(open, rest.find('\n', open) - open);
        }
    }
    return unknown;
}

std::string start_macro_call(const MachineSetup& m) {
    std::string call = m.macros.start;
    for (const StartParam& p : m.macros.start_params) {
        switch (p.arg) {
        case StartArg::Bed:
            call += fmt::format(" {}={}", p.name, m.bed_temp);
            break;
        case StartArg::Nozzle:
            call += fmt::format(" {}={}", p.name, m.nozzle_temp);
            break;
        case StartArg::Chamber:
            call += fmt::format(" {}=0", p.name);
            break;
        case StartArg::Material:
            // A cut name would pick another material's settings, so only a macro that
            // cannot run without one gets it.
            if (const std::string safe = param_safe_prefix(m.material);
                p.required || (!safe.empty() && safe == m.material)) {
                call += fmt::format(" {}={}", p.name, safe.empty() ? "UNKNOWN" : safe);
            }
            break;
        case StartArg::Tool:
            if (m.start_tool >= 0 || p.required) {
                call += fmt::format(" {}={}", p.name, std::max(0, m.start_tool));
            }
            break;
        }
    }
    return call;
}

namespace {

std::string set_nozzle_line(const MachineSetup& m, int target_c) {
    return fmt::format("SET_HEATER_TEMPERATURE HEATER={} TARGET={}", heater_short_name(m.heater),
                       target_c);
}

} // namespace

std::vector<std::string> filament_change_lines(const MachineSetup& m, int tool) {
    std::vector<std::string> out;
    if (m.macros.commands.filament_change.empty()) {
        out.push_back(fmt::format("T{}", tool)); // DISPLAY_NUMBERING_OK: gcode
    } else {
        out = command_lines(m.macros.commands.filament_change, m, tool);
    }
    out.emplace_back("G90");
    out.emplace_back("M83");
    out.push_back(set_nozzle_line(m, m.nozzle_temp));
    out.push_back(heat_wait_line(m.heater, m.nozzle_temp));
    out.emplace_back("M220 S100");
    out.emplace_back("M221 S100");
    return out;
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
    std::vector<std::string> start;
    bool start_heats = true;
    if (!m.macros.commands.start.empty()) {
        start = command_lines(m.macros.commands.start, m, m.start_tool);
    } else if (!m.macros.start.empty()) {
        if (m.macros.home_before_start) {
            start.emplace_back("G28");
        }
        start.push_back(start_macro_call(m));
        start_heats = m.macros.start_takes(StartArg::Bed) && m.macros.start_takes(StartArg::Nozzle);
    }
    // The test's extruder is heated by name: a T parameter on M104/M109 is
    // an error where tools are lanes, and on a changer it targets a tool, not
    // a heater.
    const std::string heat_nozzle = set_nozzle_line(m, m.nozzle_temp);
    out.emplace_back("G90");
    if (start.empty() || !start_heats) {
        // Nothing will heat the machine for us, or the macro takes no
        // temperatures: start heating now. A macro that does take them is left
        // to its own order, which often probes with a cool nozzle.
        if (m.heated_bed) {
            out.push_back(fmt::format("M140 S{}", m.bed_temp));
        }
        out.push_back(heat_nozzle);
    }
    if (start.empty()) {
        out.emplace_back("G28");
    } else {
        out.insert(out.end(), start.begin(), start.end());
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
    // Klipper keeps both factors from print to print, and either one makes the speed or flow a
    // test print is labeled with untrue.
    out.emplace_back("M220 S100");
    out.emplace_back("M221 S100");
    return out;
}

std::vector<std::string> machine_finish_lines(const MachineSetup& m, JobEnd end) {
    std::vector<std::string> out;
    const bool completed = end == JobEnd::Completed;
    if (completed) {
        if (!m.macros.commands.end.empty()) {
            out = command_lines(m.macros.commands.end, m, m.start_tool);
        } else if (!m.macros.end.empty()) {
            out.push_back(m.macros.end);
        } else {
            out.emplace_back("G91");
            out.emplace_back("G1 Z10 F600");
            out.emplace_back("G90");
        }
    }
    // Cool down even after an end macro: not every one turns everything off.
    out.push_back(set_nozzle_line(m, 0));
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

double e_per_mm(double w, double h, double filament_diameter_mm, double flow_ratio) {
    const double r = filament_diameter_mm / 2.0;
    return flow_ratio * (w * h) / (M_PI * r * r);
}

double move_seconds(double length_mm, double speed_mm_s) {
    return length_mm / std::max(1.0, speed_mm_s);
}

bool hold_speed_to_flow(float& speed_mm_s, float max_flow_mm3_s, float layer_mm,
                        float line_width_mm, double flow_ratio) {
    if (max_flow_mm3_s <= 0.0f || flow_ratio <= 0.0) {
        return false;
    }
    const float most = max_flow::whole_speed_for_flow(
        max_flow_mm3_s, layer_mm, static_cast<float>(line_width_mm * flow_ratio));
    if (most >= 1.0f && speed_mm_s > most) {
        speed_mm_s = most;
        return true;
    }
    return false;
}

std::vector<std::string> prime_line_lines(const PrintArea& bed, float first_layer_mm,
                                          double line_width_mm, float filament_diameter_mm,
                                          float max_flow_mm3_s, double flow_ratio) {
    const double travel_f = 150.0 * 60.0;
    const double cx = (bed.x_min + bed.x_max) / 2.0;
    const double prime_x0 = std::max<double>(bed.x_min + 10.0, cx - 40.0);
    const double prime_y = bed.y_min + 5.0;
    const double prime_len = 60.0;
    const double prime_width = line_width_mm * kPrimeWidthFactor;
    const double prime_epm =
        e_per_mm(prime_width, first_layer_mm, filament_diameter_mm, flow_ratio);
    float prime_speed = kPrimeSpeedMmS;
    hold_speed_to_flow(prime_speed, max_flow_mm3_s, first_layer_mm, static_cast<float>(prime_width),
                       flow_ratio);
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

bool draws_prime(const MachineSetup& m, std::optional<int> filament_tool) {
    const bool changes = filament_tool || !m.select_head_gcode.empty();
    return !m.start_purges || (changes && !m.macros.start_takes(StartArg::Tool));
}

double prime_seconds(const MachineSetup& m, std::optional<int> filament_tool) {
    return draws_prime(m, filament_tool) ? 6.0 : 0.0;
}

OpenedPrint open_test_print(const MachineSetup& m, const PrintOpening& o) {
    OpenedPrint opened;
    auto& out = opened.lines;
    const auto add = [&out](const std::vector<std::string>& lines) {
        out.insert(out.end(), lines.begin(), lines.end());
    };
    out.push_back(fmt::format("; generated by HelixScreen {}", o.title));
    add(o.notes);
    out.push_back(fmt::format("; estimated printing time (normal mode) = {}m {}s", o.seconds / 60,
                              o.seconds % 60));
    out.push_back(fmt::format("; total layer number: {}", o.layers));
    out.push_back(fmt::format("; layer_height = {:.3g}", o.layer_mm));
    out.push_back(fmt::format("; first_layer_height = {:.3g}", o.first_layer_mm));
    out.push_back(fmt::format("; max_z_height = {:.2f}", o.height_mm));
    out.push_back(fmt::format("; first_layer_temperature = {}", m.nozzle_temp));
    out.push_back(fmt::format("; first_layer_bed_temperature = {}", m.bed_temp));
    if (!o.filament_tool) {
        out.push_back(fmt::format("; filament used [mm] = {:.1f}", o.filament_mm));
    }
    if (!m.material.empty()) {
        out.push_back(fmt::format("; filament_type = {}", m.material));
    }
    add(o.on_file);
    add(machine_ready_lines(m));
    if (o.filament_tool) {
        add(filament_change_lines(m, *o.filament_tool));
    }
    out.emplace_back("G90");
    out.emplace_back("M83");
    add(o.on_ready);
    out.emplace_back("M107");
    if (o.prime_fits && draws_prime(m, o.filament_tool)) {
        // A line taller than about half its width does not stick to the plate.
        const double height = std::min(o.first_layer_mm, 0.6 * o.line_width_mm);
        add(prime_line_lines(o.area, static_cast<float>(height), o.line_width_mm,
                             o.filament_diameter_mm, o.max_flow_mm3_s, m.flow_ratio));
        opened.retracted = true;
    } else {
        out.emplace_back("G1 Z5 F600");
    }
    return opened;
}

} // namespace helix::tuning
