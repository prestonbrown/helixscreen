// SPDX-License-Identifier: GPL-3.0-or-later

#include "material_z_offset_start_macro.h"

#include "print_start_analyzer.h"

#include <algorithm>
#include <climits>
#include <iterator>

namespace helix::material_zoffset::start_macro {

using namespace macro_edit;

namespace {

constexpr const char* kRootFile = "printer.cfg";

/// Whether @p macro, or a macro it calls, runs @p name.
bool reaches(const std::map<std::string, std::string>& files, const Macros& macros,
             const Macro& macro, const std::string& name, std::set<std::string>& visiting) {
    if (!visiting.insert(macro.name).second)
        return false;
    for (const auto& line : read_body(files, macro).lines) {
        if (line.command.name == name)
            return true;
        const auto called = macros.find(line.command.name);
        if (called != macros.end() && reaches(files, macros, called->second, name, visiting))
            return true;
    }
    return false;
}

/// A run of top-level lines: one command, or a whole Jinja block.
struct Unit {
    int first = 0; ///< file line
    Traits traits;
    bool commands = false; ///< has a command of its own
    bool calls_macro = false;
};

/// Commands that can home, probe, touch the bed or move the Z offset, by name. The mesh
/// commands (BED_MESH_*) are judged on their own.
bool may_reset_offset(const std::string& name) {
    static const char* const kParts[] = {"HOME",      "HOMING", "G28",          "TOUCH",
                                         "PROBE",     "TAP",    "TILT",         "LEVEL",
                                         "CALIBRATE", "BEACON", "CARTOGRAPHER", "Z_OFFSET"};
    if (name.find("BED_MESH") != std::string::npos || name == "G29")
        return false;
    return std::any_of(std::begin(kParts), std::end(kParts),
                       [&](const char* part) { return name.find(part) != std::string::npos; });
}

/// Whether the macro, or one it calls, sets a Z offset that is not a literal zero.
bool sets_own_offset(const std::map<std::string, std::string>& files, const Macros& macros,
                     const Macro& macro) {
    for (const auto& line : read_body(files, macro).lines) {
        std::set<std::string> visiting{macro.name};
        if (traits_of(files, macros, line.command, visiting).own_z_offset)
            return true;
    }
    return false;
}

/// The file line to put the call ahead of; nullopt when no place is certain.
std::optional<int> place_for(const PrinterConfig& config, const Macros& macros,
                             const Macro& macro) {
    const auto& files = config.files;
    const Body body = read_body(files, macro);
    if (!body.balanced)
        return std::nullopt;
    std::vector<Unit> units;
    for (const auto& line : body.lines) {
        if (line.depth == 0)
            units.push_back({line.index, {}, false, false});
        Unit& unit = units.back();
        std::set<std::string> visiting{macro.name};
        unit.traits.add(traits_of(files, macros, line.command, visiting));
        if (!line.command.name.empty()) {
            unit.commands = true;
            unit.calls_macro |= macros.count(line.command.name) > 0 && line.depth == 0;
        }
    }
    // A macro that only calls another one has nothing of its own to place a line in.
    const auto with_commands =
        std::count_if(units.begin(), units.end(), [](const Unit& u) { return u.commands; });
    if (with_commands == 1 &&
        std::any_of(units.begin(), units.end(), [](const Unit& u) { return u.calls_macro; }))
        return std::nullopt;

    size_t fresh = units.size();
    for (size_t i = 0; i < units.size(); ++i) {
        if (units[i].traits.fresh_mesh) {
            fresh = i;
            break;
        }
    }
    int last = -1;
    for (size_t i = 0; i < units.size(); ++i) {
        const Traits& t = units[i].traits;
        // A unit that measures a mesh and also levels, or also loads one, cannot be split:
        // which comes first depends on a condition the config does not settle.
        if (t.fresh_mesh && (t.levels || t.stored_mesh))
            return std::nullopt;
        if (i > fresh && (t.levels || t.stored_mesh))
            return std::nullopt;
        if (i < fresh && (t.levels || t.clears_mesh || t.stored_mesh))
            last = static_cast<int>(i);
    }
    if (last < 0)
        return std::nullopt;
    for (size_t i = 0; i < units.size(); ++i) {
        if (units[i].traits.sets_z_offset && static_cast<int>(i) > last)
            return std::nullopt;
        // The line goes in ahead of printing, never into it.
        if (units[i].traits.prints && static_cast<int>(i) <= last)
            return std::nullopt;
    }
    // After the spot only what is known not to home, probe or touch the Z offset may run.
    std::set<std::string> loaded;
    for (const auto& name : config.loaded_macros)
        loaded.insert(upper(name));
    std::set<std::string> saved_before;
    for (size_t i = 0; i < units.size(); ++i) {
        const Traits& t = units[i].traits;
        const bool after = static_cast<int>(i) > last;
        if (!after) {
            saved_before.insert(t.saved.begin(), t.saved.end());
            continue;
        }
        for (const auto& name : t.called) {
            if (may_reset_offset(name) || (loaded.count(name) && !macros.count(name)))
                return std::nullopt;
        }
        for (const auto& state : t.restored) {
            if (saved_before.count(state))
                return std::nullopt;
        }
    }
    const size_t next = static_cast<size_t>(last) + 1;
    return next < units.size() ? units[next].first : macro.gcode.end_line + 1;
}

Plan by_hand(Why why, const std::string& macro = {}, const std::string& file = {}) {
    Plan plan;
    plan.kind = Kind::ByHand;
    plan.why = why;
    plan.macro = macro;
    plan.file = file;
    return plan;
}

} // namespace

Plan plan(const PrinterConfig& config, const std::string& helper, const std::string& line) {
    if (!config.files.count(kRootFile))
        return by_hand(Why::NoConfig);
    const Macros macros = read_macros(config.files);
    const std::vector<std::string> names(std::begin(PrintStartAnalyzer::kMacroNames),
                                         std::end(PrintStartAnalyzer::kMacroNames));
    std::vector<std::string> unused;
    const std::string name = pick_macro(config, macros, names, unused);
    if (name.empty())
        return by_hand(Why::NoMacro);
    const auto found = macros.find(name);
    if (found == macros.end())
        return by_hand(Why::OutsideConfig, name);
    const Macro& macro = found->second;
    std::set<std::string> visiting;
    if (reaches(config.files, macros, macro, helper, visiting)) {
        Plan done;
        done.kind = Kind::Calls;
        done.macro = name;
        done.file = macro.file;
        return done;
    }
    if (sets_own_offset(config.files, macros, macro))
        return by_hand(Why::OwnZOffset, name, macro.file);
    if (managed_by_firmware(macro.file, config.files.at(macro.file))) {
        Plan managed;
        managed.kind = Kind::Managed;
        managed.macro = name;
        managed.file = macro.file;
        return managed;
    }
    if (config.write_refused || config.read_only.count(macro.file))
        return by_hand(Why::ReadOnly, name, macro.file);
    if (config.save_config_pending)
        return by_hand(Why::StagedValues, name, macro.file);
    const auto before = place_for(config, macros, macro);
    if (!before)
        return by_hand(Why::NoSafePlace, name, macro.file);
    const auto edited = system::KlipperConfigEditor::insert_value_line(
        config.files.at(macro.file), macro.section, "gcode", *before, line + kLineMark);
    if (!edited)
        return by_hand(Why::NoSafePlace, name, macro.file);
    auto files = config.files;
    files[macro.file] = *edited;
    Plan add;
    add.kind = Kind::Add;
    add.macro = name;
    add.file = macro.file;
    add.files = rewrites(config.files, files);
    // Found again in the new text: its neighbors are what the preview shows.
    const Macros after = read_macros(files);
    const auto edited_macro = after.find(name);
    if (edited_macro != after.end()) {
        const auto lines = split(files.at(macro.file));
        for (int i = edited_macro->second.gcode.line_number + 1;
             i <= edited_macro->second.gcode.end_line; ++i) {
            if (lines[i].find(kLineMark) != std::string::npos) {
                add.edit = describe(lines, after, name, macro.file, i, false);
                break;
            }
        }
    }
    return add;
}

} // namespace helix::material_zoffset::start_macro
