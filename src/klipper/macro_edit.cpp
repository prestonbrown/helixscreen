// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_edit.h"

#include "core/text_io.h"
#include "klipper_config_includes.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>

namespace helix::macro_edit {

using system::ConfigKey;
using system::KlipperConfigEditor;

namespace {
constexpr const char* kRootFile = "printer.cfg";
constexpr const char* kMacroPrefix = "gcode_macro ";
constexpr int kMaxCallDepth = 8;
} // namespace

std::string upper(std::string text) {
    for (char& c : text)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

std::string trimmed(std::string_view text) {
    return std::string(helix::text_io::trim(text));
}

std::vector<std::string> split(const std::string& content) {
    std::vector<std::string> lines;
    for (std::string_view line : helix::text_io::lines(content))
        lines.emplace_back(line);
    return lines;
}

// G-code and Jinja, as far as placing a line needs them

/// A config line as Klipper reads it: everything from a '#' is gone, and a ';' comment is
/// no command either.
std::string code_of(std::string_view line) {
    return trimmed(line.substr(0, line.find_first_of("#;")));
}

Command read_command(std::string_view line) {
    Command command;
    const std::string code = code_of(line);
    std::string gcode;
    for (size_t i = 0; i < code.size(); ++i) {
        if (code[i] != '{') {
            gcode += code[i];
            continue;
        }
        const size_t close = code.find(code.compare(i, 2, "{%") == 0 ? "%}" : "}", i);
        const size_t end = close == std::string::npos ? code.size() : close;
        if (i + 1 < code.size() && code[i + 1] == '%') {
            std::string tag = trimmed(std::string_view(code).substr(i + 2, end - i - 2));
            if (!tag.empty() && tag.front() == '-')
                tag = trimmed(std::string_view(tag).substr(1));
            const std::string word = tag.substr(0, tag.find_first_of(" \t("));
            const bool block = word == "if" || word == "for" || word == "macro" || word == "call" ||
                               word == "filter" || word == "with" || word == "block" ||
                               word == "raw" ||
                               (word == "set" && tag.find('=') == std::string::npos);
            if (block)
                ++command.depth_change;
            else if (word.rfind("end", 0) == 0)
                --command.depth_change;
            gcode += ' ';
            i = end + 1;
        } else {
            gcode += '?'; // an expression: a value not known until it runs
            i = end;
        }
    }
    for (std::string_view rest = gcode; !rest.empty();) {
        const size_t start = rest.find_first_not_of(" \t\r");
        if (start == std::string_view::npos)
            break;
        rest.remove_prefix(start);
        const size_t end = std::min(rest.find_first_of(" \t\r"), rest.size());
        const std::string word(rest.substr(0, end));
        rest.remove_prefix(end);
        command.text += (command.text.empty() ? "" : " ") + word;
        if (command.name.empty())
            command.name = upper(word);
        else
            command.params.push_back(word);
    }
    // Only a word of letters, digits, '_' and '.' (or an expression in one) is a command. A
    // continuation line of a multi-line expression, "(probe_count[0])," is not.
    if (command.name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.?") !=
        std::string::npos) {
        command.name.clear();
        command.params.clear();
    }
    return command;
}

/// Every macro's effective gcode: the last definition Klipper reads wins.
Macros read_macros(const std::map<std::string, std::string>& files) {
    std::vector<system::ConfigSegment> read_order;
    (void)system::resolve_active_files(files, kRootFile, 5, &read_order);
    Macros macros;
    for (const auto& segment : read_order) {
        const std::string& content = files.at(segment.file);
        const int first_line =
            static_cast<int>(std::count(content.begin(), content.begin() + segment.begin, '\n'));
        const auto structure = KlipperConfigEditor::parse_structure(
            content.substr(segment.begin, segment.end - segment.begin));
        for (const auto& [section, parsed] : structure.sections) {
            if (section.rfind(kMacroPrefix, 0) != 0)
                continue;
            auto gcode = structure.find_key(section, "gcode");
            if (!gcode)
                continue;
            gcode->line_number += first_line;
            gcode->end_line += first_line;
            const std::string name = upper(trimmed(section.substr(std::strlen(kMacroPrefix))));
            macros[name] = {name, section, segment.file, *gcode};
        }
    }
    return macros;
}

Body read_body(const std::map<std::string, std::string>& files, const Macro& macro) {
    const auto lines = split(files.at(macro.file));
    Body body;
    int depth = 0;
    for (int i = macro.gcode.line_number; i <= macro.gcode.end_line; ++i) {
        const bool key_line = i == macro.gcode.line_number;
        Body::Line line{i, depth, read_command(key_line ? macro.gcode.value : lines[i]), lines[i]};
        depth += line.command.depth_change;
        body.balanced &= depth >= 0;
        body.lines.push_back(std::move(line));
    }
    body.balanced &= depth == 0;
    return body;
}

Traits traits_of(const std::map<std::string, std::string>& files, const Macros& macros,
                 const Command& command, std::set<std::string>& visiting) {
    static const std::set<std::string> kPreparing = {"G28",
                                                     "G29",
                                                     "G32",
                                                     "G34",
                                                     "M109",
                                                     "M190",
                                                     "M191",
                                                     "TEMPERATURE_WAIT",
                                                     "QUAD_GANTRY_LEVEL",
                                                     "Z_TILT_ADJUST",
                                                     "BED_MESH_CALIBRATE",
                                                     "BED_MESH_PROFILE",
                                                     "SCREWS_TILT_CALCULATE",
                                                     "CALIBRATE_Z",
                                                     "PROBE"};
    Traits traits;
    traits.prepares = kPreparing.count(command.name) > 0;
    traits.moves = command.name == "G28" || command.name == "G29";
    static const std::set<std::string> kLeveling = {
        "G28",         "G32",  "G34", "QUAD_GANTRY_LEVEL", "Z_TILT_ADJUST", "SCREWS_TILT_CALCULATE",
        "CALIBRATE_Z", "PROBE"};
    traits.levels = kLeveling.count(command.name) > 0;
    traits.clears_mesh = command.name == "BED_MESH_CLEAR";
    traits.fresh_mesh = command.name == "G29" || command.name == "BED_MESH_CALIBRATE" ||
                        command.name == "BED_MESH_CALIBRATE_BASE";
    if (!command.name.empty())
        traits.called.insert(command.name);
    if (command.name == "SET_GCODE_OFFSET") {
        for (const auto& raw : command.params) {
            const std::string p = upper(raw);
            const bool adjust = p.rfind("Z_ADJUST=", 0) == 0;
            if (!adjust && p.rfind("Z=", 0) != 0)
                continue;
            traits.sets_z_offset = true;
            const std::string value = p.substr(p.find('=') + 1);
            const bool zero = !adjust && value.find('0') != std::string::npos &&
                              value.find_first_not_of("+-0.") == std::string::npos;
            traits.own_z_offset |= !zero;
        }
    }
    // Commands that leave their result in the gcode offset itself: a Z calibration that stores
    // its measurement as the offset, an applied probe or endstop offset, a tap or touch of the
    // bed. A call that sets the offset afterwards would erase what they measured.
    static const std::set<std::string> kLeavesOffset = {"CALIBRATE_Z", "AUTO_OFFSET_Z"};
    static const char* const kLeavesOffsetParts[] = {"TAP", "TOUCH", "Z_OFFSET_APPLY",
                                                     "AUTO_OFFSET"};
    if (kLeavesOffset.count(command.name) ||
        std::any_of(
            std::begin(kLeavesOffsetParts), std::end(kLeavesOffsetParts),
            [&](const char* part) { return command.name.find(part) != std::string::npos; })) {
        traits.sets_z_offset = true;
        traits.own_z_offset = true;
    }
    if (command.name == "SAVE_GCODE_STATE" || command.name == "RESTORE_GCODE_STATE") {
        std::string state = "default";
        for (const auto& raw : command.params) {
            if (upper(raw).rfind("NAME=", 0) == 0)
                state = raw.substr(5);
        }
        (command.name[0] == 'S' ? traits.saved : traits.restored).insert(state);
    }
    traits.stored_mesh =
        command.name == "BED_MESH_PROFILE" &&
        std::any_of(command.params.begin(), command.params.end(),
                    [](const std::string& p) { return upper(p).rfind("LOAD=", 0) == 0; });
    if (command.name == "G0" || command.name == "G1" || command.name == "G2" ||
        command.name == "G3") {
        bool xy = false;
        bool extrudes = false;
        for (const auto& raw : command.params) {
            const std::string p = upper(raw);
            xy |= p[0] == 'X' || p[0] == 'Y';
            traits.moves |= p[0] == 'X' || p[0] == 'Y' || p[0] == 'Z';
            if (p[0] == 'E' && p.size() > 1) {
                const std::string value = p.substr(p[1] == '=' ? 2 : 1);
                extrudes = !value.empty() && value[0] != '-' &&
                           value.find_first_not_of("0.") != std::string::npos;
            }
        }
        traits.prints = xy && extrudes;
    }
    // A tool change runs the macro of the tool named by an expression: any of them.
    std::vector<const Macro*> run;
    if (command.name == "T?") {
        for (const auto& [name, macro] : macros) {
            if (name.size() > 1 && name[0] == 'T' &&
                name.find_first_not_of("0123456789", 1) == std::string::npos)
                run.push_back(&macro);
        }
    } else if (const auto called = macros.find(command.name); called != macros.end()) {
        run.push_back(&called->second);
    }
    for (const Macro* macro : run) {
        if (visiting.size() >= kMaxCallDepth || !visiting.insert(macro->name).second)
            continue;
        for (const auto& line : read_body(files, *macro).lines)
            traits.add(traits_of(files, macros, line.command, visiting));
        visiting.erase(macro->name);
    }
    return traits;
}

bool calls(const std::map<std::string, std::string>& files, const Macro& from,
           const std::string& name) {
    const Body body = read_body(files, from);
    return std::any_of(body.lines.begin(), body.lines.end(),
                       [&](const Body::Line& l) { return l.command.name == name; });
}

/// The macro a slicer calls among @p names: one none of the others calls, a public name
/// before a hidden one. "" when the printer has none. The rest nothing calls go to
/// @p others.
std::string pick_macro(const PrinterConfig& config, const Macros& macros,
                       const std::vector<std::string>& names, std::vector<std::string>& others) {
    std::vector<std::string> present;
    for (const auto& name : names) {
        const bool loaded = std::any_of(config.loaded_macros.begin(), config.loaded_macros.end(),
                                        [&](const std::string& m) { return upper(m) == name; });
        if (loaded || macros.count(name))
            present.push_back(name);
    }
    std::vector<std::string> outer;
    for (const auto& name : present) {
        const bool wrapped =
            std::any_of(present.begin(), present.end(), [&](const std::string& other) {
                const auto it = macros.find(other);
                return other != name && it != macros.end() && calls(config.files, it->second, name);
            });
        if (!wrapped)
            outer.push_back(name);
    }
    if (outer.empty())
        outer = present; // macros that call each other: no outer one to find
    if (outer.empty())
        return {};
    std::stable_partition(outer.begin(), outer.end(),
                          [](const std::string& n) { return n[0] != '_'; });
    for (size_t i = 1; i < outer.size(); ++i) {
        if (outer[i][0] != '_')
            others.push_back(outer[i]);
    }
    return outer.front();
}

std::vector<system::FileRewrite> rewrites(const std::map<std::string, std::string>& before,
                                          const std::map<std::string, std::string>& after) {
    std::vector<system::FileRewrite> files;
    for (const auto& [path, content] : after) {
        if (content != before.at(path))
            files.push_back({path, before.at(path), content});
    }
    return files;
}

static std::string neighbor(const std::vector<std::string>& lines, int index) {
    return index >= 0 && index < static_cast<int>(lines.size()) ? trimmed(lines[index])
                                                                : std::string();
}

/// The macro whose gcode holds line @p index of @p file; empty for none.
std::string macro_at(const Macros& macros, const std::string& file, int index) {
    for (const auto& [name, macro] : macros) {
        if (macro.file == file && index > macro.gcode.line_number && index <= macro.gcode.end_line)
            return name;
    }
    return {};
}

MacroEdit describe(const std::vector<std::string>& lines, const Macros& macros,
                   const std::string& macro, const std::string& file, int index, bool removed) {
    MacroEdit edit;
    edit.macro = macro;
    edit.file = file;
    edit.line = trimmed(lines[index]);
    edit.line_number = index + 1;
    edit.previous = neighbor(lines, index - 1);
    edit.next = neighbor(lines, index + 1);
    edit.removed = removed;
    if (const auto it = macros.find(macro); it != macros.end()) {
        edit.at_start = index == it->second.gcode.line_number + 1;
        edit.at_end = index == it->second.gcode.end_line;
    }
    return edit;
}

void Traits::add(const Traits& o) {
    prepares |= o.prepares;
    prints |= o.prints;
    moves |= o.moves;
    levels |= o.levels;
    clears_mesh |= o.clears_mesh;
    fresh_mesh |= o.fresh_mesh;
    stored_mesh |= o.stored_mesh;
    sets_z_offset |= o.sets_z_offset;
    own_z_offset |= o.own_z_offset;
    called.insert(o.called.begin(), o.called.end());
    saved.insert(o.saved.begin(), o.saved.end());
    restored.insert(o.restored.begin(), o.restored.end());
}

bool managed_by_firmware(const std::string& path, const std::string& content) {
    for (std::string_view rest = path;;) {
        const size_t slash = rest.find('/');
        if (slash == std::string_view::npos)
            break;
        std::string folder = upper(std::string(rest.substr(0, slash)));
        for (const char* tail : {"READONLY", "READ-ONLY", "READ_ONLY"}) {
            const size_t n = std::strlen(tail);
            if (folder.size() >= n && folder.compare(folder.size() - n, n, tail) == 0)
                return true;
        }
        rest.remove_prefix(slash + 1);
    }
    static const char* const kLostEdits[] = {
        "DO NOT EDIT",         "DO NOT MODIFY",      "DON'T EDIT",
        "WILL BE OVERWRITTEN", "EDITS WILL BE LOST", "WILL RESET THIS FILE",
        "UPDATES WILL RESET",  "READ ONLY",          "READ-ONLY"};
    // The user's own file starts with the user's own comments.
    if (path == kRootFile)
        return false;
    for (std::string_view line : helix::text_io::lines(content)) {
        const std::string text = trimmed(line);
        if (text.empty())
            continue;
        // Only the header: the first line of config ends it. Klipper's own SAVE_CONFIG
        // block ("#*#") is at the end of a file and says nothing about the rest.
        if ((text[0] != '#' && text[0] != ';') || text.rfind("#*#", 0) == 0)
            break;
        const std::string upper_text = upper(text);
        for (const char* phrase : kLostEdits) {
            if (upper_text.find(phrase) != std::string::npos)
                return true;
        }
    }
    return false;
}

} // namespace helix::macro_edit
