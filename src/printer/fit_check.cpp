// SPDX-License-Identifier: GPL-3.0-or-later
#include "fit_check.h"

#include "core/temperature_units.h"
#include "core/text_io.h"
#include "gcode_wait_line.h"
#include "json_utils.h"
#include "lvgl.h"
#include "nozzle_size.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>

namespace helix {

namespace {

using json = nlohmann::json;

/// Positions and temperatures within this of a limit are at it: the record
/// rounds to 4 decimals, and a gcode step is 0.001 mm.
constexpr double kLimitEpsilon = 1e-4;

/// Nozzle diameters this close are the same nozzle.
constexpr double kNozzleTolerance = 0.005;

constexpr const char* kVolumeStandard = "standard";
constexpr const char* kVolumeHighFlow = "high_flow";

constexpr std::array<const char*, 3> kAxisNames = {"x", "y", "z"};

/// A finite JSON number; anything else (bool and numeric strings included) is unset.
std::optional<double> number(const json& v) {
    if (!v.is_number()) {
        return std::nullopt;
    }
    const double d = json_util::as_double(v, NAN);
    return std::isfinite(d) ? std::optional<double>(d) : std::nullopt;
}

const json* section(const json& settings, const char* name) {
    return json_util::find_object(settings, name);
}

/// A numeric option: @p fallback when the section leaves it out, unset when it
/// holds something that is not a number, or when there is no section.
std::optional<double> option(const json* sec, const char* key,
                             std::optional<double> fallback = std::nullopt) {
    if (sec == nullptr) {
        return std::nullopt;
    }
    const json* v = json_util::find_member(*sec, key);
    if (v == nullptr) {
        return fallback;
    }
    return number(*v);
}

/// The number after @p prefix in @p name when the rest is all digits ("" reads
/// as 0 when @p empty_is_zero); nullopt otherwise.
std::optional<int> numbered(std::string_view name, std::string_view prefix, bool empty_is_zero) {
    if (name.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
    }
    const std::string_view rest = name.substr(prefix.size());
    if (rest.empty()) {
        return empty_is_zero ? std::optional<int>(0) : std::nullopt;
    }
    if (!std::all_of(rest.begin(), rest.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }
    return text_io::parse_int<int>(rest);
}

json axes_json(const FitAxes& axes) {
    json out = json::array();
    for (const auto& v : axes) {
        out.push_back(v ? json(*v) : json(nullptr));
    }
    return out;
}

FitFinding finding(FitKind kind, FitSeverity severity) {
    FitFinding f;
    f.kind = kind;
    f.severity = severity;
    return f;
}

/// A printer name compared without case, spaces or punctuation.
std::string model_key(std::string_view name) {
    std::string out;
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

/// A printer name as the model comparison reads it: model_key() with each point
/// revision (".1", ".2", ".4") dropped, so a file sliced for a Voron V0.1 fits a
/// V0.2.
std::string model_family_key(std::string_view name) {
    std::string cut;
    for (size_t i = 0; i < name.size(); ++i) {
        if (name[i] == '.') {
            while (i + 1 < name.size() &&
                   std::isalnum(static_cast<unsigned char>(name[i + 1])) != 0) {
                ++i;
            }
            continue;
        }
        cut.push_back(name[i]);
    }
    return model_key(cut);
}

/// The trimmed items of a list a slicer writes, separated by ',' or ';'.
/// Empty items are kept, so an item's position is its extruder number.
std::vector<std::string> list_items(std::string_view text) {
    std::string normalized(text);
    std::replace(normalized.begin(), normalized.end(), ';', ',');
    std::vector<std::string> items;
    for (std::string_view token : text_io::lines(normalized, ',')) {
        items.emplace_back(text_io::trim(token));
    }
    return items;
}

std::vector<double> numbers_in(std::string_view text) {
    std::vector<double> out;
    for (const std::string& token : list_items(text)) {
        if (auto v = text_io::parse_double(token); v && std::isfinite(*v)) {
            out.push_back(*v);
        }
    }
    return out;
}

std::vector<std::string> volume_types_in(std::string_view text) {
    return fit_known_volume_types(list_items(text));
}

/// Clears each "standard" the slicer had no other choice than: entry i of
/// @p variants (`"A,B";"A"`, by extruder) offers no High Flow variant.
void drop_forced_standard(std::vector<std::string>& types, std::string_view variants) {
    for (std::string& type : types) {
        const size_t end = variants.find(';');
        if (type == kVolumeStandard && !variants.empty() &&
            model_key(variants.substr(0, end)).find("highflow") == std::string::npos) {
            type.clear();
        }
        variants.remove_prefix(end == std::string_view::npos ? variants.size() : end + 1);
    }
    if (std::all_of(types.begin(), types.end(), [](const std::string& t) { return t.empty(); })) {
        types.clear();
    }
}

void raise(std::optional<double>& target, double value) {
    if (!target || value > *target) {
        target = value;
    }
}

} // namespace

FitMachine fit_machine_from_settings(const json& settings) {
    FitMachine m;
    if (!settings.is_object()) {
        return m;
    }
    const json* printer = section(settings, "printer");
    if (printer != nullptr) {
        if (const json* k = json_util::find_member(*printer, "kinematics"); k && k->is_string()) {
            m.kinematics = text_io::to_lower(k->get_ref<const std::string&>());
        }
    }

    if (m.kinematics == "delta") {
        m.print_radius = option(printer, "print_radius");
        if (!m.print_radius) {
            m.print_radius = option(printer, "delta_radius");
        }
        m.axis_min[2] = option(printer, "minimum_z_position", 0.0);
        for (const char* tower : {"stepper_a", "stepper_b", "stepper_c"}) {
            if (auto e = option(section(settings, tower), "position_endstop")) {
                m.axis_max[2] = m.axis_max[2] ? std::min(*m.axis_max[2], *e) : *e;
            }
        }
    } else {
        for (size_t i = 0; i < kAxisNames.size(); ++i) {
            const json* stepper =
                section(settings, (std::string("stepper_") + kAxisNames[i]).c_str());
            m.axis_min[i] = option(stepper, "position_min", 0.0);
            m.axis_max[i] = option(stepper, "position_max");
        }
        if (const json* carriage = section(settings, "dual_carriage")) {
            const std::string axis = json_util::safe_string(*carriage, "axis", "x");
            const int i = axis == "x" ? 0 : axis == "y" ? 1 : -1;
            const auto low = option(carriage, "position_min", 0.0);
            const auto high = option(carriage, "position_max");
            if (i >= 0) {
                if (low && m.axis_min[i]) {
                    m.axis_min[i] = std::min(*m.axis_min[i], *low);
                }
                if (high && m.axis_max[i]) {
                    m.axis_max[i] = std::max(*m.axis_max[i], *high);
                }
            }
        }
    }

    std::map<int, const json*> extruders;
    int tool_macros = 0;
    json_util::for_each_member(settings, [&](const std::string& name, const json& value) {
        if (auto n = numbered(name, "extruder", true); n && value.is_object()) {
            extruders[*n] = &value;
        } else if (auto t = numbered(name, "gcode_macro t", false)) {
            tool_macros = std::max(tool_macros, *t + 1);
        }
    });
    for (const auto& [n, sec] : extruders) {
        if (auto t = option(sec, "max_temp")) {
            raise(m.max_extruder_temp, *t);
        }
        if (auto d = option(sec, "nozzle_diameter")) {
            m.nozzle_diameters.push_back(*d);
        }
    }
    m.max_bed_temp = option(section(settings, "heater_bed"), "max_temp");
    const int tools = std::max(static_cast<int>(extruders.size()), tool_macros);
    if (tools > 0) {
        m.tool_count = tools;
    }
    m.tool_count_confirmed = !extruders.empty() && static_cast<int>(extruders.size()) >= tools;
    return m;
}

std::string fit_nozzle_volume_type(std::string_view text) {
    const std::string key = model_key(text);
    if (key == "standard") {
        return kVolumeStandard;
    }
    return key == "highflow" ? kVolumeHighFlow : std::string();
}

std::vector<std::string> fit_known_volume_types(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    out.reserve(raw.size());
    bool any_known = false;
    for (const std::string& r : raw) {
        out.push_back(fit_nozzle_volume_type(r));
        any_known = any_known || !out.back().empty();
    }
    if (!any_known) {
        out.clear();
    }
    return out;
}

FitMachine fit_machine_with_live_nozzles(FitMachine base, const std::vector<FitLiveNozzle>& live) {
    for (size_t i = 0; i < live.size(); ++i) {
        if (i < base.nozzle_diameters.size()) {
            const double config = base.nozzle_diameters[i];
            base.nozzle_diameters[i] =
                nozzle_size::resolve(live[i].diameter, config).value_or(config);
        }
        if (std::string type = fit_nozzle_volume_type(live[i].volume_type); !type.empty()) {
            if (base.nozzle_volume_types.size() <= i) {
                base.nozzle_volume_types.resize(i + 1);
            }
            base.nozzle_volume_types[i] = std::move(type);
        }
    }
    return base;
}

FitMachine fit_machine_for_screen(FitMachine base, std::string model, bool filament_system,
                                  double y_shrink_mm) {
    base.model = std::move(model);
    if (filament_system) {
        base.tool_count.reset();
    }
    if (y_shrink_mm > 0.0 && base.axis_max[1]) {
        *base.axis_max[1] -= y_shrink_mm;
    }
    return base;
}

namespace {

// A tool number names a filament slot as often as a nozzle: a one-filament
// file sliced on filament 4 says T3 in its accounting, or selects T3 once,
// and Klipper runs an unknown T3 as a no-op. So a one-tool printer prints
// any one-tool file, and only a file needing more tools than the printer
// has blocks; a number past the last otherwise asks. The tools judged are
// the ones the file sends, where known: a manual filament change swaps
// through M600 on the one tool and never sends the next T, so a file whose
// lines cannot be read only asks (@p sent_unreadable).
std::optional<FitFinding> too_many_tools(const FitMachine& machine, const std::set<int>& tools,
                                         bool sent_unreadable) {
    if (!machine.tool_count || tools.empty()) {
        return std::nullopt;
    }
    const int highest = *tools.rbegin();
    const int needed = static_cast<int>(tools.size());
    const bool one_on_one = *machine.tool_count == 1 && needed == 1;
    if (highest < *machine.tool_count || one_on_one) {
        return std::nullopt;
    }
    const bool blocks =
        machine.tool_count_confirmed && needed > *machine.tool_count && !sent_unreadable;
    FitFinding f = finding(FitKind::TooManyTools, blocks ? FitSeverity::Block : FitSeverity::Warn);
    f.tool = highest;
    f.limit = *machine.tool_count;
    return f;
}

// The tools sent are judged only when they account for every filament used:
// each filament is a tool the file sends, one a manual change marker names,
// or the tool it starts on. The starting tool is the first T sent; a file
// that sends none starts on whatever filament is loaded, taken as the lowest
// filament no marker names (Orca marks every change but the first). A pause
// vouches for nothing, and a tool macro can switch tools without a T line, so
// either way the file is judged on the filaments it uses.
const std::set<int>& tools_judged(const FitFile& file) {
    if (!file.sent || file.sent->tool_select_macros) {
        return file.tools;
    }
    const auto& sent = *file.sent;
    std::optional<int> start;
    if (sent.tools.empty()) {
        for (int t : file.tools) {
            if (sent.manual_change_tools.count(t) == 0) {
                start = t;
                break;
            }
        }
    }
    for (int t : file.tools) {
        if (sent.tools.count(t) == 0 && sent.manual_change_tools.count(t) == 0 && start != t) {
            return file.tools;
        }
    }
    return sent.tools;
}

} // namespace

namespace {

/// A file tool and the extruder it prints on.
struct ToolHead {
    size_t tool;
    size_t extruder;
};

// The nozzles to compare: each tool the file uses (every tool when it names
// none) paired with its extruder, through the lane map where tool numbers name
// lanes, else extruder i. A tool with no known extruder is left out. A
// printer's own filament remapping at print start is not followed.
std::vector<ToolHead> judged_heads(const FitMachine& machine, const FitFile& file) {
    std::vector<ToolHead> heads;
    const size_t tool_count =
        std::max(file.nozzle_diameters.size(), file.nozzle_volume_types.size());
    for (size_t tool = 0; tool < tool_count; ++tool) {
        if (!file.tools.empty() && file.tools.count(static_cast<int>(tool)) == 0) {
            continue;
        }
        if (machine.tool_extruder.empty()) {
            heads.push_back({tool, tool});
        } else if (tool < machine.tool_extruder.size() && machine.tool_extruder[tool] >= 0) {
            heads.push_back({tool, static_cast<size_t>(machine.tool_extruder[tool])});
        }
    }
    return heads;
}

} // namespace

bool fit_wants_tools_sent(const FitMachine& machine, const FitFile& file) {
    return !file.sent && too_many_tools(machine, file.tools, file.sent_unreadable).has_value();
}

std::vector<FitFinding> check_fit(const FitMachine& machine, const FitFile& file) {
    std::vector<FitFinding> out;

    const std::optional<FitBox>& box = file.travel ? file.travel : file.print;
    if (box) {
        for (size_t i = 0; i < kAxisNames.size(); ++i) {
            const auto& low = box->min[i];
            const auto& limit_low = machine.axis_min[i];
            if (low && limit_low && *low < *limit_low - kLimitEpsilon) {
                FitFinding f = finding(FitKind::OutOfBounds, FitSeverity::Block);
                f.axis = kAxisNames[i];
                f.side = "min";
                f.value = *low;
                f.limit = *limit_low;
                out.push_back(std::move(f));
            }
            const auto& high = box->max[i];
            const auto& limit_high = machine.axis_max[i];
            if (high && limit_high && *high > *limit_high + kLimitEpsilon) {
                FitFinding f = finding(FitKind::OutOfBounds, FitSeverity::Block);
                f.axis = kAxisNames[i];
                f.side = "max";
                f.value = *high;
                f.limit = *limit_high;
                out.push_back(std::move(f));
            }
        }
        if (machine.print_radius) {
            // The box's farthest edge from the centre. Its corners are farther,
            // but a round part need not fill them, so only an edge is certain.
            std::optional<double> reach;
            for (const FitAxes* end : {&box->min, &box->max}) {
                for (size_t i = 0; i < 2; ++i) {
                    if ((*end)[i]) {
                        raise(reach, std::fabs(*(*end)[i]));
                    }
                }
            }
            if (reach && *reach > *machine.print_radius + kLimitEpsilon) {
                FitFinding f = finding(FitKind::OutOfBounds, FitSeverity::Block);
                f.axis = "radius";
                f.side = "max";
                f.value = *reach;
                f.limit = *machine.print_radius;
                out.push_back(std::move(f));
            }
        }
    }

    const struct {
        const char* heater;
        const std::optional<double>& value;
        const std::optional<double>& limit;
    } heaters[] = {{"extruder", file.max_hotend_temp, machine.max_extruder_temp},
                   {"heater_bed", file.max_bed_temp, machine.max_bed_temp}};
    for (const auto& h : heaters) {
        if (h.value && h.limit && *h.value > *h.limit + kLimitEpsilon) {
            FitFinding f = finding(FitKind::TempOverMax, FitSeverity::Block);
            f.heater = h.heater;
            f.value = *h.value;
            f.limit = *h.limit;
            out.push_back(std::move(f));
        }
    }

    if (auto f = too_many_tools(machine, tools_judged(file), !file.sent && file.sent_unreadable)) {
        out.push_back(std::move(*f));
    }

    const std::vector<ToolHead> heads = judged_heads(machine, file);
    for (const ToolHead& head : heads) {
        if (head.tool >= file.nozzle_diameters.size() ||
            head.extruder >= machine.nozzle_diameters.size()) {
            continue;
        }
        const double want = file.nozzle_diameters[head.tool];
        const double have = machine.nozzle_diameters[head.extruder];
        if (std::fabs(want - have) > kNozzleTolerance) {
            FitFinding f = finding(FitKind::NozzleMismatch, FitSeverity::Warn);
            f.tool = static_cast<int>(head.tool);
            f.several_tools = machine.nozzle_diameters.size() > 1;
            f.value = want;
            f.limit = have;
            out.push_back(std::move(f));
        }
    }
    for (const ToolHead& head : heads) {
        if (head.tool >= file.nozzle_volume_types.size() ||
            head.extruder >= machine.nozzle_volume_types.size()) {
            continue;
        }
        std::string want = fit_nozzle_volume_type(file.nozzle_volume_types[head.tool]);
        std::string have = fit_nozzle_volume_type(machine.nozzle_volume_types[head.extruder]);
        if (!want.empty() && !have.empty() && want != have) {
            FitFinding f = finding(FitKind::NozzleFlowMismatch, FitSeverity::Warn);
            f.tool = static_cast<int>(head.tool);
            f.several_tools =
                std::max(machine.nozzle_diameters.size(), machine.nozzle_volume_types.size()) > 1;
            f.file_volume_type = std::move(want);
            f.printer_volume_type = std::move(have);
            out.push_back(std::move(f));
        }
    }

    const std::string a = model_family_key(file.printer_model);
    const std::string b = model_family_key(machine.model);
    if (!a.empty() && !b.empty() && a.find(b) == std::string::npos &&
        b.find(a) == std::string::npos) {
        FitFinding f = finding(FitKind::PrinterModelMismatch, FitSeverity::Note);
        f.file_model = file.printer_model;
        f.printer_model = machine.model;
        out.push_back(std::move(f));
    }
    return out;
}

bool fit_blocks(const std::vector<FitFinding>& findings) {
    return std::any_of(findings.begin(), findings.end(),
                       [](const FitFinding& f) { return f.severity == FitSeverity::Block; });
}

std::optional<FitSeverity> fit_worst(const std::vector<FitFinding>& findings) {
    std::optional<FitSeverity> worst;
    for (const FitFinding& f : findings) {
        if (!worst || static_cast<int>(f.severity) > static_cast<int>(*worst)) {
            worst = f.severity;
        }
    }
    return worst;
}

bool fit_warns(const std::vector<FitFinding>& findings) {
    return std::any_of(findings.begin(), findings.end(),
                       [](const FitFinding& f) { return f.severity == FitSeverity::Warn; });
}

std::optional<FitBox> fit_box_from_json(const json& j) {
    const json* lo = json_util::find_member(j, "min");
    const json* hi = json_util::find_member(j, "max");
    if (lo == nullptr || hi == nullptr || !lo->is_array() || !hi->is_array()) {
        return std::nullopt;
    }
    FitBox box;
    for (size_t i = 0; i < 3; ++i) {
        if (i < lo->size()) {
            box.min[i] = number((*lo)[i]);
        }
        if (i < hi->size()) {
            box.max[i] = number((*hi)[i]);
        }
    }
    return box;
}

namespace {

template <typename T>
void add_optional(json_util::ObjectBuilder& out, const char* key, const std::optional<T>& v) {
    if (v) {
        out.add(key, *v);
    } else {
        out.add(key, nullptr);
    }
}

} // namespace

json fit_machine_json(const FitMachine& m) {
    json nozzles = json::array();
    for (double d : m.nozzle_diameters) {
        nozzles.push_back(d);
    }
    json_util::ObjectBuilder out;
    out.add("kinematics", m.kinematics)
        .add("axis_min", axes_json(m.axis_min))
        .add("axis_max", axes_json(m.axis_max));
    add_optional(out, "print_radius", m.print_radius);
    add_optional(out, "max_extruder_temp", m.max_extruder_temp);
    add_optional(out, "max_bed_temp", m.max_bed_temp);
    add_optional(out, "tool_count", m.tool_count);
    out.add("tool_count_confirmed", m.tool_count_confirmed)
        .add("nozzle_diameters", std::move(nozzles))
        .add_strings("nozzle_volume_types", m.nozzle_volume_types)
        .add("model", m.model);
    return out.build();
}

json fit_finding_json(const FitFinding& f) {
    json_util::ObjectBuilder detail;
    const char* kind = "";
    switch (f.kind) {
    case FitKind::OutOfBounds:
        kind = "out_of_bounds";
        detail.add("axis", f.axis).add("side", f.side).add("value", f.value).add("limit", f.limit);
        break;
    case FitKind::TempOverMax:
        kind = "temp_over_max";
        detail.add("heater", f.heater).add("value", f.value).add("limit", f.limit);
        break;
    case FitKind::TooManyTools:
        kind = "too_many_tools";
        detail.add("tool", f.tool).add("limit", static_cast<int>(f.limit));
        break;
    case FitKind::NozzleMismatch:
        kind = "nozzle_mismatch";
        detail.add("tool", f.tool).add("file", f.value).add("printer", f.limit);
        break;
    case FitKind::NozzleFlowMismatch:
        kind = "nozzle_flow_mismatch";
        detail.add("tool", f.tool)
            .add("file", f.file_volume_type)
            .add("printer", f.printer_volume_type);
        break;
    case FitKind::PrinterModelMismatch:
        kind = "printer_model_mismatch";
        detail.add("file", f.file_model).add("printer", f.printer_model);
        break;
    }
    json_util::ObjectBuilder out;
    out.add("kind", kind)
        .add("severity", f.severity == FitSeverity::Block  ? "block"
                         : f.severity == FitSeverity::Warn ? "warn"
                                                           : "note")
        .add("detail", detail.build());
    return out.build();
}

std::string fit_finding_text(const FitFinding& f) {
    switch (f.kind) {
    case FitKind::OutOfBounds:
        if (f.axis == "radius") {
            return fmt::format(fmt::runtime(lv_tr("Reaches {:g} mm from the center, past this "
                                                  "printer's {:g} mm radius.")),
                               f.value, f.limit);
        }
        return fmt::format(fmt::runtime(f.side == "min"
                                            ? lv_tr("Moves to {} {:g} mm, below this printer's "
                                                    "{:g} mm.")
                                            : lv_tr("Moves to {} {:g} mm, past this printer's "
                                                    "{:g} mm.")),
                           text_io::to_upper(f.axis), f.value, f.limit);
    case FitKind::TempOverMax:
        return fmt::format(
            fmt::runtime(f.heater == "heater_bed" ? lv_tr("Heats the bed to {}, above this "
                                                          "printer's {} limit.")
                                                  : lv_tr("Heats the nozzle to {}, above this "
                                                          "printer's {} limit.")),
            units::format_display_temp(f.value), units::format_display_temp(f.limit));
    case FitKind::TooManyTools:
        return fmt::format(fmt::runtime(lv_tr("Uses tool T{}, and this printer's last tool is "
                                              "T{}.")),
                           f.tool, static_cast<int>(f.limit) - 1);
    case FitKind::NozzleMismatch:
        if (!f.several_tools) {
            return fmt::format(fmt::runtime(lv_tr("Sliced for a {:g} mm nozzle; the printer has "
                                                  "{:g} mm.")),
                               f.value, f.limit);
        }
        return fmt::format(fmt::runtime(lv_tr("Sliced for a {:g} mm nozzle on T{}; the printer "
                                              "has {:g} mm.")),
                           f.value, f.tool, f.limit);
    case FitKind::NozzleFlowMismatch: {
        const bool high_flow_file = f.file_volume_type == kVolumeHighFlow;
        if (!f.several_tools) {
            return high_flow_file ? lv_tr("Sliced for a High Flow nozzle; the printer has a "
                                          "standard one.")
                                  : lv_tr("Sliced for a standard nozzle; the printer has High "
                                          "Flow.");
        }
        return fmt::format(fmt::runtime(high_flow_file
                                            ? lv_tr("Sliced for a High Flow nozzle on T{}; the "
                                                    "printer has a standard one.")
                                            : lv_tr("Sliced for a standard nozzle on T{}; the "
                                                    "printer has High Flow.")),
                           f.tool);
    }
    case FitKind::PrinterModelMismatch:
        return fmt::format(fmt::runtime(lv_tr("Sliced for {}, not {}.")), f.file_model,
                           f.printer_model);
    }
    return {};
}

std::string fit_findings_text(const std::vector<FitFinding>& findings, FitSeverity at_least) {
    std::string lines;
    for (const FitFinding& f : findings) {
        if (static_cast<int>(f.severity) < static_cast<int>(at_least)) {
            continue;
        }
        if (!lines.empty()) {
            lines += "\n";
        }
        lines += fit_finding_text(f);
    }
    return lines;
}

std::vector<FitFinding> fit_nozzle_mismatches(const FitMachine& machine, const FitFile& file) {
    std::vector<FitFinding> out;
    for (FitFinding& f : check_fit(machine, file)) {
        if (f.kind == FitKind::NozzleMismatch) {
            out.push_back(std::move(f));
        }
    }
    return out;
}

std::string fit_nozzle_mismatch_text(const std::vector<FitFinding>& mismatches) {
    std::string text;
    bool one_size = true;
    for (const FitFinding& f : mismatches) {
        if (!text.empty()) {
            text += "\n";
        }
        text += fit_finding_text(f);
        one_size = one_size && std::fabs(f.value - mismatches.front().value) <= kNozzleTolerance;
    }
    text += "\n\n";
    if (one_size && !mismatches.empty()) {
        text += fmt::format(
            fmt::runtime(lv_tr("If a {:g} mm nozzle is fitted, set it in Settings > Printing > "
                               "Toolhead.")),
            mismatches.front().value);
    } else {
        text += lv_tr("If the nozzles are fitted as the file says, set them in Settings > "
                      "Printing > Toolhead.");
    }
    return text;
}

FitHeadFacts fit_head_facts(std::string_view head) {
    FitHeadFacts facts;
    // Last value wins per key, as a slicer that repeats a key means its last.
    std::map<std::string, std::string, std::less<>> config;
    std::map<std::string, std::string> cura_nozzles;
    for (std::string_view raw : text_io::lines(head)) {
        std::string_view line = text_io::trim(raw);
        if (line.empty()) {
            continue;
        }
        if (line[0] == ';') {
            const std::string_view text = text_io::trim(line.substr(1));
            if (const size_t eq = text.find(" = "); eq != std::string_view::npos) {
                const std::string_view key = text_io::trim(text.substr(0, eq));
                if (key == "printer_model" || key == "nozzle_diameter" ||
                    key == "nozzle_volume_type" || key == "extruder_variant_list") {
                    config[std::string(key)] = std::string(text_io::trim(text.substr(eq + 3)));
                }
            } else if (const size_t colon = text.find(':'); colon != std::string_view::npos) {
                const std::string key(text_io::trim(text.substr(0, colon)));
                const std::string value(text_io::trim(text.substr(colon + 1)));
                if (key == "TARGET_MACHINE.NAME" || key == "MACHINE_NAME") {
                    config[key] = value;
                } else if (const std::string_view suffix = ".NOZZLE.DIAMETER";
                           key.rfind("EXTRUDER_TRAIN.", 0) == 0 && key.size() > suffix.size() &&
                           std::string_view(key).substr(key.size() - suffix.size()) == suffix) {
                    cura_nozzles[key] = value;
                }
            }
            continue;
        }
        const HeaterTargetLine set = heater_target_line(line);
        if (!set.target) {
            continue;
        }
        if (set.heater == "heater_bed") {
            raise(facts.max_bed_temp, *set.target);
        } else if (set.heater.rfind("extruder", 0) == 0) {
            raise(facts.max_hotend_temp, *set.target);
        }
    }
    for (const char* key : {"printer_model", "TARGET_MACHINE.NAME", "MACHINE_NAME"}) {
        if (auto it = config.find(key); it != config.end() && !it->second.empty()) {
            facts.printer_model = it->second;
            break;
        }
    }
    if (auto it = config.find("nozzle_diameter"); it != config.end()) {
        facts.nozzle_diameters = numbers_in(it->second);
    }
    if (auto it = config.find("nozzle_volume_type"); it != config.end()) {
        facts.nozzle_volume_types = volume_types_in(it->second);
        drop_forced_standard(facts.nozzle_volume_types, config["extruder_variant_list"]);
    }
    if (facts.nozzle_diameters.empty()) {
        for (const auto& [key, value] : cura_nozzles) {
            if (auto v = text_io::parse_double(value); v && std::isfinite(*v)) {
                facts.nozzle_diameters.push_back(*v);
            }
        }
    }
    return facts;
}

namespace {

bool has_known_volume_type(const std::vector<std::string>& types) {
    return std::any_of(types.begin(), types.end(), [](const std::string& t) { return !t.empty(); });
}

} // namespace

FitFile fit_file_from_sources(const std::optional<FitFile>& record, const FitHeadFacts* head,
                              const std::optional<FileMetadata>& metadata,
                              const std::optional<FitBox>& preview_bounds, std::set<int> tools,
                              std::optional<gcode::ToolsSent> sent) {
    FitFile file = record.value_or(FitFile{});
    if (!file.print && !file.travel && preview_bounds) {
        file.print = preview_bounds;
    }
    if (!file.max_hotend_temp || !file.max_bed_temp) {
        std::optional<double> hotend;
        std::optional<double> bed;
        if (head != nullptr) {
            hotend = head->max_hotend_temp;
            bed = head->max_bed_temp;
        }
        if (metadata && metadata->first_layer_extr_temp > 0.0) {
            raise(hotend, metadata->first_layer_extr_temp);
        }
        if (metadata && metadata->first_layer_bed_temp > 0.0) {
            raise(bed, metadata->first_layer_bed_temp);
        }
        if (!file.max_hotend_temp) {
            file.max_hotend_temp = hotend;
        }
        if (!file.max_bed_temp) {
            file.max_bed_temp = bed;
        }
    }
    if (file.printer_model.empty() && head != nullptr) {
        file.printer_model = head->printer_model;
    }
    if (file.nozzle_diameters.empty() && head != nullptr) {
        file.nozzle_diameters = head->nozzle_diameters;
    }
    if (file.nozzle_diameters.empty() && metadata) {
        // A fork's per-extruder list beats the one diameter.
        file.nozzle_diameters = metadata->nozzle_diameter_list;
        if (file.nozzle_diameters.empty() && metadata->nozzle_diameter > 0.0) {
            file.nozzle_diameters = {metadata->nozzle_diameter};
        }
    }
    if (!has_known_volume_type(file.nozzle_volume_types)) {
        // The head's flow types answer before the metadata's; a list that names
        // none known does not stop the next source.
        if (head != nullptr && has_known_volume_type(head->nozzle_volume_types)) {
            file.nozzle_volume_types = head->nozzle_volume_types;
        } else if (metadata) {
            // Filament i is taken to print on extruder i.
            file.nozzle_volume_types = fit_known_volume_types(metadata->filament_volume_types);
        }
    }
    if (!tools.empty()) {
        file.tools = std::move(tools);
    }
    if (!file.sent) {
        file.sent = std::move(sent);
    }
    return file;
}

} // namespace helix
