// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_save.h"

#include "core/text_io.h"
#include "klipper_config_includes.h"
#include "print_start_analyzer.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iterator>
#include <tuple>

namespace helix::skew_save {

using system::ConfigEdit;
using system::ConfigKey;
using system::KlipperConfigEditor;

CornerFit corners_fit(double skew, const BedLimits& limits) {
    CornerFit fit;
    for (const double x : {limits.bed.x_min, limits.bed.x_max}) {
        for (const double y : {limits.bed.y_min, limits.bed.y_max}) {
            const double moved = x - y * skew; // skew_correction.py's calc_skew
            fit.missing_low_mm = std::max(fit.missing_low_mm, limits.axes.x_min - moved);
            fit.missing_high_mm = std::max(fit.missing_high_mm, moved - limits.axes.x_max);
        }
    }
    return fit;
}

namespace {

constexpr const char* kRootFile = "printer.cfg";
constexpr const char* kSkewSection = "skew_correction";
constexpr const char* kMacroPrefix = "gcode_macro ";
constexpr const char* kCancelMacro = "CANCEL_PRINT";
constexpr const char* kBlockBegin = "#HelixScreen skew correction: begin";
constexpr const char* kBlockEnd = "#HelixScreen skew correction: end";
/// `#HelixScreen set [section] key to value, line was: <line>` records an option changed
/// in place, so removal can put the line back.
constexpr const char* kRecordPrefix = "#HelixScreen set [";
constexpr int kMaxCallDepth = 8;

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

/// The byte where line @p index starts, or content.size() past the last.
size_t line_offset(const std::string& content, int index) {
    size_t offset = 0;
    for (int i = 0; i < index; ++i) {
        const size_t newline = content.find('\n', offset);
        if (newline == std::string::npos)
            return content.size();
        offset = newline + 1;
    }
    return offset;
}

/// @p content without line @p index; the inverse of appending or inserting it.
std::string without_line(const std::string& content, int index) {
    size_t begin = line_offset(content, index);
    const size_t newline = content.find('\n', begin);
    std::string result = content;
    if (newline != std::string::npos) {
        result.erase(begin, newline + 1 - begin);
        return result;
    }
    // The last line, with no newline of its own: the one before it goes instead.
    if (begin > 0) {
        --begin;
        if (begin > 0 && result[begin - 1] == '\r')
            --begin;
    }
    result.erase(begin);
    return result;
}

// G-code and Jinja, as far as placing a line needs them

/// A config line as Klipper reads it: everything from a '#' is gone, and a ';' comment is
/// no command either.
std::string code_of(std::string_view line) {
    return trimmed(line.substr(0, line.find_first_of("#;")));
}

struct Command {
    std::string name; ///< uppercased; empty for a blank or template-only line
    std::vector<std::string> params;
    int depth_change = 0; ///< Jinja blocks opened less those closed
    std::string text;     ///< the line's G-code with single spaces
};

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
    return command;
}

bool is_load_or_set(const Command& c) {
    if (c.name == "SET_SKEW")
        return true;
    return c.name == "SKEW_PROFILE" &&
           std::any_of(c.params.begin(), c.params.end(),
                       [](const std::string& p) { return upper(p).rfind("LOAD=", 0) == 0; });
}

bool is_clear(const Command& c) {
    return c.name == "SET_SKEW" && c.params.size() == 1 && upper(c.params[0]) == "CLEAR=1";
}

bool is_our_load(const Command& c) {
    return c.name == "SKEW_PROFILE" && c.params.size() == 1 &&
           c.params[0] == std::string("LOAD=") + kProfileName;
}

bool is_off_load(const Command& c) {
    return c.text == kOffLine;
}

/// A line that leaves correction off.
bool turns_correction_off(const Command& c) {
    return is_clear(c) || is_off_load(c);
}

/// What running a line does, itself or through the macros it calls.
struct Traits {
    bool prepares = false; ///< homes, levels or waits for heat
    bool prints = false;   ///< extrudes while moving in XY
    bool moves = false;
    void add(const Traits& o) {
        prepares |= o.prepares;
        prints |= o.prints;
        moves |= o.moves;
    }
};

struct Macro {
    std::string name; ///< uppercased
    std::string section;
    std::string file;
    ConfigKey gcode; ///< line numbers within @c file
};

using Macros = std::map<std::string, Macro>;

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

/// A macro's gcode, one entry per file line, the key's own line first.
struct Body {
    struct Line {
        int index = 0; ///< in the file
        int depth = 0; ///< Jinja blocks open when it starts
        Command command;
        std::string raw;
    };
    std::vector<Line> lines;
    bool balanced = true;
};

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
    const auto called = macros.find(command.name);
    if (called != macros.end() && visiting.size() < kMaxCallDepth &&
        visiting.insert(command.name).second) {
        for (const auto& line : read_body(files, called->second).lines)
            traits.add(traits_of(files, macros, line.command, visiting));
        visiting.erase(command.name);
    }
    return traits;
}

/// The file line to put the load ahead of: before the first top-level line or Jinja block
/// that prints once everything that homes, levels or heats is done, else past the end.
int load_position(const std::map<std::string, std::string>& files, const Macros& macros,
                  const Macro& macro) {
    const Body body = read_body(files, macro);
    const int end = macro.gcode.end_line + 1;
    if (!body.balanced)
        return end;
    struct Unit {
        int first = 0;
        Traits traits;
    };
    std::vector<Unit> units;
    for (const auto& line : body.lines) {
        if (line.depth == 0)
            units.push_back({line.index, {}});
        std::set<std::string> visiting{macro.name};
        units.back().traits.add(traits_of(files, macros, line.command, visiting));
    }
    size_t from = 0;
    for (size_t i = 0; i < units.size(); ++i) {
        if (units[i].traits.prepares)
            from = i + 1;
    }
    for (size_t i = from; i < units.size(); ++i) {
        if (units[i].traits.prints && units[i].first > macro.gcode.line_number)
            return units[i].first;
    }
    return end;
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

/// The top of a macro already turns correction off: our line, or one that does the same,
/// ahead of anything that moves. @p off says which commands do.
bool clears_first(const std::map<std::string, std::string>& files, const Macros& macros,
                  const Macro& macro, const std::set<std::string>& also,
                  bool (*off)(const Command&)) {
    for (const auto& line : read_body(files, macro).lines) {
        if (line.raw.find(kLineMark) != std::string::npos && off(line.command))
            return true;
        if (line.depth == 0) {
            if (off(line.command) || also.count(line.command.name))
                return true;
        }
        std::set<std::string> visiting{macro.name};
        if (traits_of(files, macros, line.command, visiting).moves)
            break;
    }
    return false;
}

/// The first skew command of the user's own in @p macro or the print macros it wraps.
std::string own_skew_command(const std::map<std::string, std::string>& files, const Macros& macros,
                             const Macro& macro, const std::vector<std::string>& wrapped,
                             bool clear_allowed) {
    for (const auto& line : read_body(files, macro).lines) {
        const Command& c = line.command;
        if (is_load_or_set(c)) {
            const bool ours = clear_allowed ? turns_correction_off(c) : is_our_load(c);
            if (!ours)
                return macro.name + ": " + c.text;
        }
        if (c.name != macro.name && macros.count(c.name) &&
            std::find(wrapped.begin(), wrapped.end(), c.name) != wrapped.end()) {
            const auto found =
                own_skew_command(files, macros, macros.at(c.name), {}, clear_allowed);
            if (!found.empty())
                return found;
        }
    }
    return {};
}

std::map<std::string, system::SectionLocation>
section_map(const std::map<std::string, std::string>& files) {
    return KlipperConfigEditor().resolve_includes(files, kRootFile);
}

/// The options a section of the root's SAVE_CONFIG block names.
std::set<std::string> autosaved_keys(const std::string& root, const std::string& section) {
    std::set<std::string> keys;
    bool in_block = false;
    bool in_section = false;
    for (const auto& line : split(root)) {
        in_block |= line.rfind("#*# <", 0) == 0;
        if (!in_block || line.rfind("#*# ", 0) != 0)
            continue;
        const std::string text = trimmed(std::string_view(line).substr(4));
        if (!text.empty() && text[0] == '[')
            in_section = text == "[" + section + "]";
        else if (in_section)
            keys.insert(trimmed(std::string_view(text).substr(0, text.find_first_of(":="))));
    }
    return keys;
}

std::string eol_of(const std::string& content) {
    return content.find("\r\n") != std::string::npos ? "\r\n" : "\n";
}

/// Line numbers of the marked block in @p lines, or nullopt.
std::optional<std::pair<int, int>> find_block(const std::vector<std::string>& lines) {
    int begin = -1;
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
        if (trimmed(lines[i]) == kBlockBegin)
            begin = i;
        else if (begin >= 0 && trimmed(lines[i]) == kBlockEnd)
            return std::make_pair(begin, i);
    }
    return std::nullopt;
}

/// A line of a CRLF file without its carriage return: another file has its own ending.
std::string without_cr(std::string line) {
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    return line;
}

struct Record {
    int line = 0;
    std::string section;
    std::string key;
    std::string set_to;
    std::string was; ///< the whole line as it was
};

std::optional<Record> parse_record(const std::string& line, int number) {
    if (line.rfind(kRecordPrefix, 0) != 0)
        return std::nullopt;
    const size_t open = std::strlen(kRecordPrefix);
    const size_t close = line.find("] ", open);
    const size_t to = line.find(" to ", close);
    const size_t was = line.find(", line was: ", to);
    if (close == std::string::npos || to == std::string::npos || was == std::string::npos)
        return std::nullopt;
    return Record{number, line.substr(open, close - open), line.substr(close + 2, to - close - 2),
                  line.substr(to + 4, was - to - 4),
                  without_cr(line.substr(was + std::strlen(", line was: ")))};
}

std::string record_line(const std::string& section, const std::string& key,
                        const std::string& value, const std::string& was) {
    return kRecordPrefix + section + "] " + key + " to " + value + ", line was: " + was;
}

/// Put @p records and @p sections into the root file's marked block, making the block ahead
/// of the SAVE_CONFIG block (which is Klipper's) when there is none.
std::string add_to_block(const std::string& root, const std::vector<std::string>& records,
                         const std::vector<std::string>& sections,
                         std::vector<std::string>& written) {
    const auto lines = split(root);
    std::vector<std::string> added = records;
    added.insert(added.end(), sections.begin(), sections.end());
    if (added.empty())
        return root;
    const std::string eol = eol_of(root);
    std::string text;
    for (const auto& line : added)
        text += line + eol;
    std::string result = root;
    std::copy_if(added.begin(), added.end(), std::back_inserter(written),
                 [](const std::string& line) { return !line.empty(); });
    if (const auto block = find_block(lines)) {
        result.insert(line_offset(root, block->second), text);
        return result;
    }
    written.insert(written.begin(), kBlockBegin);
    written.emplace_back(kBlockEnd);
    text = kBlockBegin + eol + text + kBlockEnd;
    const int save_config = KlipperConfigEditor::parse_structure(root).save_config_line;
    if (save_config >= 0) {
        result.insert(line_offset(root, save_config), text + eol);
    } else if (root.empty() || root.back() == '\n') {
        result += text + eol;
    } else {
        result += eol + text; // without_block() takes the newline back
    }
    return result;
}

/// @p content with its marked block replaced by @p keep (whole lines, may be empty).
std::string without_block(const std::string& content, const std::pair<int, int>& block,
                          const std::string& keep) {
    size_t begin = line_offset(content, block.first);
    const size_t end_start = line_offset(content, block.second);
    const size_t newline = content.find('\n', end_start);
    const size_t end = newline == std::string::npos ? content.size() : newline + 1;
    if (newline == std::string::npos && keep.empty() && begin > 0)
        begin -= begin > 1 && content[begin - 2] == '\r' ? 2 : 1;
    std::string result = content;
    result.replace(begin, end - begin, keep);
    return result;
}

std::string section_of_line(const std::string& line) {
    const size_t close = line.find(']');
    return !line.empty() && line[0] == '[' && close != std::string::npos ? line.substr(1, close - 1)
                                                                         : std::string();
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

std::string neighbor(const std::vector<std::string>& lines, int index) {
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

/// What the user adds themselves in place of a refused plan.
struct ByHand {
    std::vector<HandLine> lines;
    std::vector<std::string> config;
};

Outcome refuse(Refusal refusal, std::string detail = {}, ByHand by_hand = {}) {
    Outcome outcome;
    outcome.refusal = refusal;
    outcome.detail = std::move(detail);
    outcome.by_hand = std::move(by_hand.lines);
    outcome.by_hand_config = std::move(by_hand.config);
    return outcome;
}

/// The off profile's config lines, led by a blank one.
std::vector<std::string> off_section_lines() {
    return {"", std::string("[") + kOffProfileSection + "]", "xy_skew: 0.000000",
            "xz_skew: 0.000000", "yz_skew: 0.000000"};
}

constexpr double kMaxMarginMm = 0.5; ///< the most Happy Hare advises

/// What @p support's option has to say for @p skew.
std::string option_value(const ams::SkewSupport& support, double skew, const BedLimits& limits) {
    if (support.kind != ams::SkewSupport::Kind::NeedsMargin)
        return "True"; // i18n: do not translate
    // How far correction moves X at the far edge, to the next 0.1 mm.
    return fmt::format("{:.1f}",
                       std::ceil(std::fabs(skew) * limits.axes.y_max * 10.0 - 1e-6) / 10.0);
}

ByHand by_hand_for(const std::string& start, const std::string& end, double skew,
                   const BedLimits& limits, const std::vector<ams::SkewSupport>& filament,
                   const char* off_line) {
    ByHand hand;
    hand.lines = {{start.empty() ? "START_PRINT" : start, kLoadLine, false},
                  {end.empty() ? "END_PRINT" : end, off_line, true},
                  {kCancelMacro, off_line, true}};
    hand.config = section_lines(skew);
    hand.config.erase(hand.config.begin()); // the blank line leading the first section
    if (off_line == std::string_view(kOffLine)) {
        const auto off = off_section_lines();
        hand.config.insert(hand.config.end(), off.begin(), off.end());
    }
    for (const auto& support : filament) {
        if (support.option.empty())
            continue;
        hand.config.insert(hand.config.end(),
                           {"", "[" + support.section + "]",
                            support.option + ": " + option_value(support, skew, limits)});
    }
    return hand;
}

/// Set @p section @p key in whichever file Klipper reads it from. False when no edit works.
bool set_option(std::map<std::string, std::string>& files, const std::string& section,
                const std::vector<ConfigEdit>& edits) {
    const KlipperConfigEditor editor;
    const std::string target =
        system::config_edit_target_file(section_map(files), files.at(kRootFile), section, edits);
    if (target.empty())
        return false;
    const auto edited = editor.plan_edit(files, target, section, edits);
    for (const auto& [path, content] : edited.files)
        files[path] = content;
    return edited.error.empty();
}

/// Turn on what the filament system needs for skew, recording the line it replaces.
Refusal apply_filament(std::map<std::string, std::string>& files, const ams::SkewSupport& support,
                       double skew, const BedLimits& limits, Plan& plan,
                       std::vector<std::string>& records, std::string& detail) {
    using Kind = ams::SkewSupport::Kind;
    if (support.kind == Kind::CorrectsOwnMoves)
        return Refusal::None;
    if (support.kind == Kind::Unknown)
        return Refusal::FilamentSystem;

    const auto sections = section_map(files);
    const auto found = std::find_if(sections.begin(), sections.end(), [&](const auto& entry) {
        return helix::text_io::to_lower(entry.first) == support.section;
    });
    detail = "[" + support.section + "] " + support.option;
    if (found == sections.end())
        return Refusal::NotEditable;
    const std::string section = found->first;
    const std::string file = found->second.file_path;
    const auto key =
        KlipperConfigEditor::parse_structure(files.at(file)).find_key(section, support.option);
    if (!key)
        return Refusal::NotEditable;
    const std::string current = KlipperConfigEditor::config_value(key->value);

    const std::string wanted = option_value(support, skew, limits);
    if (support.kind == Kind::NeedsMargin) {
        const auto held = helix::text_io::parse_leading<double>(current);
        const double margin = helix::text_io::parse_leading<double>(wanted).value_or(0.0);
        if (held && *held >= margin)
            return Refusal::None;
        // It moves the purge and the brush away from the edge by as much.
        if (margin > kMaxMarginMm)
            return Refusal::FilamentSystem;
    } else if (helix::text_io::to_lower(current) == "true") {
        return Refusal::None;
    }
    const std::string was = without_cr(split(files.at(file))[key->line_number]);
    if (!set_option(files, section, {{ConfigEdit::Type::SET_VALUE, support.option, wanted}}))
        return Refusal::NotEditable;
    plan.values.push_back({file, section, support.option, current, wanted});

    // An earlier save's record keeps the line from before the first one.
    auto& root = files[kRootFile];
    auto lines = split(root);
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
        const auto record = parse_record(lines[i], i);
        if (record && record->section == section && record->key == support.option) {
            const size_t begin = line_offset(root, i);
            root.replace(begin, without_cr(lines[i]).size(),
                         record_line(section, support.option, wanted, record->was));
            return Refusal::None;
        }
    }
    records.push_back(record_line(section, support.option, wanted, was));
    return Refusal::None;
}

} // namespace

std::vector<std::string> section_lines(double skew, bool bare, bool profile,
                                       const std::set<std::string>& autosaved) {
    std::vector<std::string> lines;
    if (bare)
        lines = {"", std::string("[") + kSkewSection + "]"};
    if (profile) {
        lines.insert(lines.end(), {"", std::string("[") + kProfileSection + "]",
                                   fmt::format("xy_skew: {:.6f}", skew)});
        // An xz or yz the SAVE_CONFIG block holds stays in force; Klipper needs all three.
        for (const char* other : {"xz_skew", "yz_skew"}) {
            if (!autosaved.count(other))
                lines.push_back(std::string(other) + ": 0.000000");
        }
    }
    return lines;
}

std::optional<double> saved_skew(const PrinterConfig& config) {
    if (!config.files.count(kRootFile))
        return std::nullopt;
    const Macros macros = read_macros(config.files);
    const bool loaded = std::any_of(macros.begin(), macros.end(), [&](const auto& entry) {
        const Body body = read_body(config.files, entry.second);
        return std::any_of(body.lines.begin(), body.lines.end(), [](const Body::Line& l) {
            return l.raw.find(kLineMark) != std::string::npos && is_our_load(l.command);
        });
    });
    const auto sections = section_map(config.files);
    const auto profile = sections.find(kProfileSection);
    if (!loaded || profile == sections.end())
        return std::nullopt;
    const auto key =
        KlipperConfigEditor::parse_structure(config.files.at(profile->second.file_path))
            .find_key(kProfileSection, "xy_skew");
    if (!key)
        return std::nullopt;
    return helix::text_io::parse_leading<double>(KlipperConfigEditor::config_value(key->value));
}

Outcome plan(const PrinterConfig& config, double skew, const BedLimits& limits,
             const std::vector<ams::SkewSupport>& filament) {
    if (!std::isfinite(skew) || std::fabs(skew) > kMaxSkew)
        return refuse(Refusal::ImplausibleSkew, fmt::format("{:.6f}", skew));
    if (!config.files.count(kRootFile))
        return refuse(Refusal::NoConfig, kRootFile);
    // Ahead of every refusal that hands out lines to add: correction would move this
    // system's cutter and bin strokes, whoever writes the lines.
    if (std::any_of(filament.begin(), filament.end(),
                    [](const auto& f) { return f.kind == ams::SkewSupport::Kind::Unknown; }))
        return refuse(Refusal::FilamentSystem);

    const Macros macros = read_macros(config.files);
    Plan result;
    result.skew = skew;
    result.fit = corners_fit(skew, limits);

    const std::vector<std::string> starts(std::begin(PrintStartAnalyzer::kMacroNames),
                                          std::end(PrintStartAnalyzer::kMacroNames));
    std::vector<std::string> ends(std::begin(PrintStartAnalyzer::kEndMacroNames),
                                  std::end(PrintStartAnalyzer::kEndMacroNames));
    result.start_macro = pick_macro(config, macros, starts, result.other_macros);
    // START_PRINT pairs with END_PRINT, PRINT_START with PRINT_END.
    if (result.start_macro.find("START_PRINT") != std::string::npos)
        std::swap(ends[0], ends[1]);
    result.end_macro = pick_macro(config, macros, ends, result.other_macros);
    std::vector<std::string> unused;
    result.cancel_macro = pick_macro(config, macros, {kCancelMacro}, unused);

    const bool switches = std::any_of(filament.begin(), filament.end(), [](const auto& f) {
        return f.kind == ams::SkewSupport::Kind::TurnsOff;
    });
    const char* off_line = switches ? kOffLine : kClearLine;
    const ByHand by_hand =
        by_hand_for(result.start_macro, result.end_macro, skew, limits, filament, off_line);
    if (result.start_macro.empty())
        return refuse(Refusal::NoStartMacro, {}, by_hand);
    if (result.end_macro.empty())
        return refuse(Refusal::NoEndMacro, {}, by_hand);
    if (result.cancel_macro.empty())
        return refuse(Refusal::NoCancelMacro, {}, by_hand);
    for (const auto& name : {result.start_macro, result.end_macro, result.cancel_macro}) {
        const auto it = macros.find(name);
        if (it == macros.end())
            return refuse(Refusal::NotEditable, name, by_hand);
    }

    const Macro& start = macros.at(result.start_macro);
    const Macro& end = macros.at(result.end_macro);
    const Macro& cancel = macros.at(result.cancel_macro);
    const auto& end_names = ends;
    for (const auto& [macro, wrapped, clear_allowed] :
         {std::tuple(&start, &starts, false), std::tuple(&end, &end_names, true),
          std::tuple(&cancel, &end_names, true)}) {
        const auto own = own_skew_command(config.files, macros, *macro, *wrapped, clear_allowed);
        if (!own.empty())
            return refuse(Refusal::Conflict, own);
    }

    // A filament system that restores by name needs the off profile loaded by name; with
    // none, a hand-written SET_SKEW CLEAR=1 does as well as the load.
    bool (*off)(const Command&) = switches ? is_off_load : turns_correction_off;

    // A line written for the other kind of filament system is swapped where it stands.
    auto files = config.files;
    for (auto& [path, content] : files) {
        auto lines = split(content);
        for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
            const Command command = read_command(lines[i]);
            if (lines[i].find(kLineMark) == std::string::npos || !turns_correction_off(command) ||
                command.text == off_line)
                continue;
            // Up to the mark, whatever spacing the line has by now.
            const size_t indent = std::min(lines[i].find_first_not_of(" \t"), lines[i].size());
            content.replace(line_offset(content, i) + indent, lines[i].find(kLineMark) - indent,
                            off_line);
            lines = split(content);
            MacroEdit edit = describe(lines, macros, macro_at(macros, path, i), path, i, false);
            edit.replaces = command.text + kLineMark;
            result.macros.push_back(std::move(edit));
        }
    }

    // Which lines are missing, judged on the config with those swapped.
    std::vector<std::string> missing;
    const Body start_body = read_body(files, start);
    if (std::none_of(start_body.lines.begin(), start_body.lines.end(),
                     [](const Body::Line& l) { return is_our_load(l.command); }))
        missing.push_back(start.name);
    if (!clears_first(files, macros, end, {}, off))
        missing.push_back(end.name);
    // Only the end macro that gets the line covers the cancel.
    if (!clears_first(files, macros, cancel, {end.name}, off))
        missing.push_back(cancel.name);

    std::vector<std::string> records;
    for (const auto& support : filament) {
        std::string detail;
        const Refusal refusal =
            apply_filament(files, support, skew, limits, result, records, detail);
        if (refusal != Refusal::None)
            return refuse(refusal, std::move(detail));
    }

    const std::string value = fmt::format("{:.6f}", skew);
    const auto sections = section_map(files);
    const bool add_bare = !sections.count(kSkewSection);
    if (add_bare)
        result.sections_added.push_back(kSkewSection);
    const auto saved = autosaved_keys(files.at(kRootFile), kProfileSection);
    const bool add_profile = !sections.count(kProfileSection);
    std::vector<std::string> block = section_lines(skew, add_bare, add_profile, saved);
    if (const auto profile = sections.find(kProfileSection); profile != sections.end()) {
        const auto key = KlipperConfigEditor::parse_structure(files.at(profile->second.file_path))
                             .find_key(kProfileSection, "xy_skew");
        const std::string held =
            key ? KlipperConfigEditor::config_value(key->value) : std::string();
        if (held.empty() || !KlipperConfigEditor::config_values_equal(held, value)) {
            std::vector<ConfigEdit> edits = {{ConfigEdit::Type::ADD_KEY, "xy_skew", value}};
            for (const char* other : {"xz_skew", "yz_skew"}) {
                if (saved.count(other))
                    continue;
                edits.push_back({ConfigEdit::Type::ADD_IF_ABSENT, other, "0.000000"});
                if (!KlipperConfigEditor::parse_structure(files.at(profile->second.file_path))
                         .find_key(kProfileSection, other))
                    result.values.push_back(
                        {profile->second.file_path, kProfileSection, other, "", "0.000000"});
            }
            if (!set_option(files, kProfileSection, edits))
                return refuse(Refusal::NotEditable, kProfileSection, by_hand);
            result.values.push_back(
                {profile->second.file_path, kProfileSection, "xy_skew", held, value});
        }
    } else {
        result.sections_added.push_back(kProfileSection);
        result.values.push_back({kRootFile, kProfileSection, "xy_skew", "", value});
    }
    if (switches && !sections.count(kOffProfileSection)) {
        const auto off = off_section_lines();
        block.insert(block.end(), off.begin(), off.end());
        result.sections_added.push_back(kOffProfileSection);
    }
    files[kRootFile] = add_to_block(files.at(kRootFile), records, block, result.lines_added);

    // Macro lines, bottom of each file first so the positions above stay good.
    const Macros current = read_macros(files);
    struct Insert {
        std::string file;
        int before = 0;
        const Macro* macro = nullptr;
        std::string line;
    };
    std::vector<Insert> inserts;
    for (const auto& name : missing) {
        const Macro& macro = current.at(name);
        const bool at_start = name == start.name;
        const int before =
            at_start ? load_position(files, current, macro) : macro.gcode.line_number + 1;
        // Nothing can go ahead of code on the key's own line.
        if (!at_start && !code_of(macro.gcode.value).empty())
            return refuse(Refusal::NotEditable, name, by_hand);
        inserts.push_back({macro.file, before, &macro,
                           (at_start ? kLoadLine : off_line) + std::string(kLineMark)});
    }
    std::sort(inserts.begin(), inserts.end(), [](const Insert& a, const Insert& b) {
        return std::tie(a.file, a.before) > std::tie(b.file, b.before);
    });
    for (const auto& insert : inserts) {
        const auto edited = KlipperConfigEditor::insert_value_line(
            files.at(insert.file), insert.macro->section, "gcode", insert.before, insert.line);
        if (!edited)
            return refuse(Refusal::NotEditable, insert.macro->name, by_hand);
        files[insert.file] = *edited;
    }
    const Macros done = read_macros(files);
    for (const auto& name : missing) {
        const Macro& macro = done.at(name);
        const auto lines = split(files.at(macro.file));
        for (int i = macro.gcode.line_number + 1; i <= macro.gcode.end_line; ++i) {
            if (lines[i].find(kLineMark) != std::string::npos) {
                result.macros.push_back(describe(lines, done, name, macro.file, i, false));
                break;
            }
        }
    }

    result.files = rewrites(config.files, files);
    for (const auto& file : result.files) {
        if (config.read_only.count(file.path))
            return refuse(Refusal::NotEditable, file.path, by_hand);
    }
    if (!result.files.empty() && config.save_config_pending)
        return refuse(Refusal::UnsavedResults);
    Outcome outcome;
    outcome.plan = std::move(result);
    return outcome;
}

Outcome remove(const PrinterConfig& config) {
    if (!config.files.count(kRootFile))
        return refuse(Refusal::NoConfig, kRootFile);
    Plan result;
    auto files = config.files;

    // Macro lines, in any file: a macro renamed since still loses its line.
    const Macros macros = read_macros(config.files);
    for (auto& [path, content] : files) {
        const auto lines = split(content);
        for (int i = static_cast<int>(lines.size()) - 1; i >= 0; --i) {
            const Command command = read_command(lines[i]);
            if (lines[i].find(kLineMark) == std::string::npos ||
                !(is_our_load(command) || turns_correction_off(command)))
                continue;
            result.macros.insert(result.macros.begin(),
                                 describe(lines, macros, macro_at(macros, path, i), path, i, true));
            content = without_line(content, i);
        }
    }

    for (auto& [path, content] : files) {
        const auto lines = split(content);
        const auto block = find_block(lines);
        if (!block)
            continue;
        std::vector<Record> records;
        std::set<std::string> in_block;
        for (int i = block->first; i <= block->second; ++i) {
            if (!trimmed(lines[i]).empty())
                result.lines_removed.push_back(lines[i]);
        }
        for (int i = block->first + 1; i < block->second; ++i) {
            if (const auto record = parse_record(lines[i], i))
                records.push_back(*record);
            const std::string section = section_of_line(lines[i]);
            if (!section.empty())
                in_block.insert(section);
        }
        content = without_block(content, *block, "");

        // Another profile anywhere, SAVE_CONFIG's included, cannot load without the bare
        // section.
        const bool other_profiles = std::any_of(files.begin(), files.end(), [](const auto& file) {
            const auto file_lines = split(file.second);
            return std::any_of(file_lines.begin(), file_lines.end(), [](const std::string& line) {
                const std::string text = line.rfind("#*# ", 0) == 0 ? line.substr(4) : line;
                return section_of_line(text).rfind(std::string(kSkewSection) + " ", 0) == 0;
            });
        });
        const bool keep_bare = other_profiles && in_block.count(kSkewSection);
        if (keep_bare) {
            content.insert(line_offset(content, block->first),
                           std::string("[") + kSkewSection + "]" + eol_of(content));
        }
        for (const auto& section : in_block) {
            if (!(keep_bare && section == kSkewSection))
                result.sections_removed.push_back(section);
        }

        const auto sections = section_map(files);
        for (const auto& record : records) {
            const auto found = sections.find(record.section);
            if (found == sections.end())
                continue;
            auto& target = files.at(found->second.file_path);
            const auto key =
                KlipperConfigEditor::parse_structure(target).find_key(record.section, record.key);
            // A value changed since is the user's own and stays.
            if (!key || KlipperConfigEditor::config_value(key->value) != record.set_to)
                continue;
            const std::string now = without_cr(split(target)[key->line_number]);
            target.replace(line_offset(target, key->line_number), now.size(), record.was);
            result.values.push_back({found->second.file_path, record.section, record.key,
                                     record.set_to,
                                     KlipperConfigEditor::config_value(
                                         record.was.substr(record.was.find_first_of(":=") + 1))});
        }
        break;
    }

    result.files = rewrites(config.files, files);
    for (const auto& file : result.files) {
        if (config.read_only.count(file.path))
            return refuse(Refusal::NotEditable, file.path);
    }
    if (!result.files.empty() && config.save_config_pending)
        return refuse(Refusal::UnsavedResults);
    Outcome outcome;
    outcome.plan = std::move(result);
    return outcome;
}

settings_apply::SettingChange as_change(const Plan& plan) {
    settings_apply::SettingChange change;
    change.section = kProfileSection;
    change.files = plan.files;
    if (plan.skew)
        change.expected = {{kProfileSection, "xy_skew", fmt::format("{:.6f}", *plan.skew)}};
    return change;
}

} // namespace helix::skew_save
