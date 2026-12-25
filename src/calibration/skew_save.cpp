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

using macro_edit::Body;
using macro_edit::code_of;
using macro_edit::Command;
using macro_edit::describe;
using macro_edit::Macro;
using macro_edit::macro_at;
using macro_edit::Macros;
using macro_edit::pick_macro;
using macro_edit::read_body;
using macro_edit::read_command;
using macro_edit::read_macros;
using macro_edit::rewrites;
using macro_edit::split;
using macro_edit::Traits;
using macro_edit::traits_of;
using macro_edit::trimmed;
using macro_edit::upper;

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

/// A firmware whose own macros load a skew profile once it is in the config, and switch it off
/// around everything but printing. Saving there writes the profile and edits no macro.
struct FirmwareProfile {
    const char* load_macro;  ///< what its start macro calls to load it
    const char* clear_macro; ///< what its end macro calls first, a plain SET_SKEW CLEAR=1
    const char* profile;     ///< the name the load macro uses when given none
};
constexpr FirmwareProfile kFirmwareProfiles[] = {
    // COSMOS (Elegoo Centauri Carbon). Its PAUSE clears and its RESUME loads as well.
    {"LOAD_SKEW_IF_EXISTS", "CLEAR_SKEW_IF_EXISTS", "my_skew_profile"},
};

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

/// Whether every parameter of @p c, a call of one of @p row's macros, leaves it on the profile
/// it takes by itself.
bool keeps_profile(const FirmwareProfile& row, const Command& c) {
    return std::all_of(c.params.begin(), c.params.end(), [&](const std::string& p) {
        const size_t eq = p.find('=');
        return eq != std::string::npos && upper(p.substr(0, eq)) == "PROFILE" &&
               p.substr(eq + 1) == row.profile;
    });
}

/// A firmware skew macro told to use a profile other than its own.
bool names_other_profile(const Command& c) {
    return std::any_of(std::begin(kFirmwareProfiles), std::end(kFirmwareProfiles),
                       [&](const FirmwareProfile& row) {
                           return (c.name == row.load_macro || c.name == row.clear_macro) &&
                                  !keeps_profile(row, c);
                       });
}

/// Whether @p macro, or a macro of @p wrapped it runs, calls @p name for @p row's profile.
bool reaches(const std::map<std::string, std::string>& files, const Macros& macros,
             const Macro& macro, std::vector<std::string> wrapped, const FirmwareProfile& row,
             const char* name) {
    wrapped.erase(std::remove(wrapped.begin(), wrapped.end(), macro.name), wrapped.end());
    const Body body = read_body(files, macro);
    return std::any_of(body.lines.begin(), body.lines.end(), [&](const Body::Line& line) {
        const Command& c = line.command;
        if (c.name == name)
            return keeps_profile(row, c);
        const auto inner = macros.find(c.name);
        return inner != macros.end() &&
               std::find(wrapped.begin(), wrapped.end(), c.name) != wrapped.end() &&
               reaches(files, macros, inner->second, wrapped, row, name);
    });
}

/// The first skew command of the user's own in @p macro or the print macros it wraps.
std::string own_skew_command(const std::map<std::string, std::string>& files, const Macros& macros,
                             const Macro& macro, std::vector<std::string> wrapped,
                             bool clear_allowed) {
    wrapped.erase(std::remove(wrapped.begin(), wrapped.end(), macro.name), wrapped.end());
    for (const auto& line : read_body(files, macro).lines) {
        const Command& c = line.command;
        if (names_other_profile(c))
            return macro.name + ": " + c.text;
        if (is_load_or_set(c)) {
            const bool ours = clear_allowed ? turns_correction_off(c) : is_our_load(c);
            if (!ours)
                return macro.name + ": " + c.text;
        }
        if (macros.count(c.name) &&
            std::find(wrapped.begin(), wrapped.end(), c.name) != wrapped.end()) {
            const auto found =
                own_skew_command(files, macros, macros.at(c.name), wrapped, clear_allowed);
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

/// The options a section of the root's SAVE_CONFIG block names, with their values.
std::map<std::string, std::string> autosaved_options(const std::string& root,
                                                     const std::string& section) {
    std::map<std::string, std::string> options;
    bool in_block = false;
    bool in_section = false;
    for (const auto& line : split(root)) {
        in_block |= line.rfind("#*# <", 0) == 0;
        if (!in_block || line.rfind("#*# ", 0) != 0)
            continue;
        const std::string text = trimmed(std::string_view(line).substr(4));
        if (!text.empty() && text[0] == '[')
            in_section = text == "[" + section + "]";
        else if (const size_t sep = text.find_first_of(":=");
                 in_section && sep != std::string::npos)
            options[trimmed(std::string_view(text).substr(0, sep))] =
                trimmed(std::string_view(text).substr(sep + 1));
    }
    return options;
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

/// The macros a slicer runs around a print, "" for one the printer has not got.
struct PrintMacros {
    std::vector<std::string> starts; ///< every name a start macro goes by
    std::vector<std::string> ends;
    std::string start;
    std::string end;
    std::string cancel;
    std::vector<std::string> others; ///< start and end macros nothing calls
};

PrintMacros print_macros(const PrinterConfig& config, const Macros& macros) {
    PrintMacros found;
    found.starts.assign(std::begin(PrintStartAnalyzer::kMacroNames),
                        std::end(PrintStartAnalyzer::kMacroNames));
    found.ends.assign(std::begin(PrintStartAnalyzer::kEndMacroNames),
                      std::end(PrintStartAnalyzer::kEndMacroNames));
    found.start = pick_macro(config, macros, found.starts, found.others);
    // START_PRINT pairs with END_PRINT, PRINT_START with PRINT_END.
    if (found.start.find("START_PRINT") != std::string::npos)
        std::swap(found.ends[0], found.ends[1]);
    found.end = pick_macro(config, macros, found.ends, found.others);
    std::vector<std::string> unused;
    found.cancel = pick_macro(config, macros, {kCancelMacro}, unused);
    return found;
}

/// The profile this printer's own macros load and clear, or nullptr. A user's copy of a macro
/// that dropped the call gets no such help.
const FirmwareProfile* firmware_profile(const std::map<std::string, std::string>& files,
                                        const Macros& macros, const PrintMacros& print) {
    const auto start = macros.find(print.start);
    const auto end = macros.find(print.end);
    const auto cancel = macros.find(print.cancel);
    if (start == macros.end() || end == macros.end() || cancel == macros.end())
        return nullptr;
    for (const auto& row : kFirmwareProfiles) {
        const auto load = macros.find(row.load_macro);
        if (load == macros.end() || !macros.count(row.clear_macro))
            continue;
        const Body body = read_body(files, load->second);
        const bool names_it =
            std::any_of(body.lines.begin(), body.lines.end(), [&](const Body::Line& l) {
                return code_of(l.raw).find(row.profile) != std::string::npos;
            });
        if (names_it && reaches(files, macros, start->second, print.starts, row, row.load_macro) &&
            reaches(files, macros, end->second, print.ends, row, row.clear_macro) &&
            reaches(files, macros, cancel->second, print.ends, row, row.clear_macro))
            return &row;
    }
    return nullptr;
}

/// What Klipper reads for @p option of @p section, "" when nothing sets it.
std::string value_in_force(const std::map<std::string, std::string>& files,
                           const std::string& section, const std::string& option) {
    const auto sections = section_map(files);
    if (const auto found = sections.find(section); found != sections.end()) {
        const auto key = KlipperConfigEditor::parse_structure(files.at(found->second.file_path))
                             .find_key(section, option);
        if (key)
            return KlipperConfigEditor::config_value(key->value);
    }
    const auto saved = autosaved_options(files.at(kRootFile), section);
    const auto value = saved.find(option);
    return value == saved.end() ? std::string() : value->second;
}

std::string profile_section(const FirmwareProfile* firmware) {
    return firmware ? std::string(kSkewSection) + " " + firmware->profile : kProfileSection;
}

} // namespace

std::vector<std::string> section_lines(double skew, bool bare, const std::string& profile,
                                       const std::set<std::string>& autosaved) {
    std::vector<std::string> lines;
    if (bare)
        lines = {"", std::string("[") + kSkewSection + "]"};
    if (!profile.empty()) {
        lines.insert(lines.end(), {"", "[" + profile + "]", fmt::format("xy_skew: {:.6f}", skew)});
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
    const FirmwareProfile* firmware =
        firmware_profile(config.files, macros, print_macros(config, macros));
    // The mark is not needed: a user can have typed the line in, as the screen asks.
    const bool loaded =
        firmware || std::any_of(macros.begin(), macros.end(), [&](const auto& entry) {
            const Body body = read_body(config.files, entry.second);
            return std::any_of(body.lines.begin(), body.lines.end(),
                               [](const Body::Line& l) { return is_our_load(l.command); });
        });
    if (!loaded)
        return std::nullopt;
    const std::string section = profile_section(firmware);
    const auto skew =
        helix::text_io::parse_leading<double>(value_in_force(config.files, section, "xy_skew"));
    return skew && *skew != 0.0 ? skew : std::nullopt;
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

    const PrintMacros print = print_macros(config, macros);
    result.start_macro = print.start;
    result.end_macro = print.end;
    result.cancel_macro = print.cancel;
    result.other_macros = print.others;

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
    for (const auto& [macro, wrapped, clear_allowed] :
         {std::tuple(&start, &print.starts, false), std::tuple(&end, &print.ends, true),
          std::tuple(&cancel, &print.ends, true)}) {
        const auto own = own_skew_command(config.files, macros, *macro, *wrapped, clear_allowed);
        if (!own.empty())
            return refuse(Refusal::Conflict, own);
    }

    const FirmwareProfile* firmware = firmware_profile(config.files, macros, print);
    // The firmware clears without changing the loaded profile's name, so a filament system
    // that restores by name would switch correction back on after the print.
    if (firmware && switches)
        return refuse(Refusal::FilamentSystem);
    const std::string section = profile_section(firmware);
    result.profile_section = section;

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
    if (!firmware && std::none_of(start_body.lines.begin(), start_body.lines.end(),
                                  [](const Body::Line& l) { return is_our_load(l.command); }))
        missing.push_back(start.name);
    if (!firmware && !clears_first(files, macros, end, {}, off))
        missing.push_back(end.name);
    // Only the end macro that gets the line covers the cancel.
    if (!firmware && !clears_first(files, macros, cancel, {end.name}, off))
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
    std::set<std::string> saved;
    for (const auto& option : autosaved_options(files.at(kRootFile), section))
        saved.insert(option.first);
    const bool add_profile = !sections.count(section);
    std::vector<std::string> block =
        section_lines(skew, add_bare, add_profile ? section : std::string(), saved);
    if (const auto profile = sections.find(section); profile != sections.end()) {
        const auto key = KlipperConfigEditor::parse_structure(files.at(profile->second.file_path))
                             .find_key(section, "xy_skew");
        const std::string held =
            key ? KlipperConfigEditor::config_value(key->value) : std::string();
        if (held.empty() || !KlipperConfigEditor::config_values_equal(held, value)) {
            std::vector<ConfigEdit> edits = {{ConfigEdit::Type::ADD_KEY, "xy_skew", value}};
            for (const char* other : {"xz_skew", "yz_skew"}) {
                if (saved.count(other))
                    continue;
                edits.push_back({ConfigEdit::Type::ADD_IF_ABSENT, other, "0.000000"});
                if (!KlipperConfigEditor::parse_structure(files.at(profile->second.file_path))
                         .find_key(section, other))
                    result.values.push_back(
                        {profile->second.file_path, section, other, "", "0.000000"});
            }
            if (!set_option(files, section, edits))
                return refuse(Refusal::NotEditable, section, by_hand);
            result.values.push_back({profile->second.file_path, section, "xy_skew", held, value});
        }
    } else {
        result.sections_added.push_back(section);
        result.values.push_back({kRootFile, section, "xy_skew", "", value});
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
        const bool managed = macro_edit::managed_by_firmware(file.path, file.before);
        if (managed || config.read_only.count(file.path)) {
            Outcome refused = refuse(Refusal::NotEditable, file.path, by_hand);
            refused.reset_by_updates = managed;
            return refused;
        }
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

    std::set<std::string> in_block;
    for (auto& [path, content] : files) {
        const auto lines = split(content);
        const auto block = find_block(lines);
        if (!block)
            continue;
        std::vector<Record> records;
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

    // Profiles that stay: Klipper's own, or typed in. One that is still loaded has nothing left
    // to correct in XY. One SAVE_CONFIG holds has lost xy_skew if Klipper saved while the block
    // set it, and Klipper does not start on a profile without it.
    std::set<std::string> no_skew;
    for (const auto& section : in_block) {
        if (!autosaved_options(files.at(kRootFile), section).empty() &&
            value_in_force(files, section, "xy_skew").empty())
            no_skew.insert(section);
    }
    PrinterConfig left = config;
    left.files = files;
    if (saved_skew(left)) {
        const Macros now = read_macros(files);
        no_skew.insert(profile_section(firmware_profile(files, now, print_macros(left, now))));
    }
    for (const auto& section : no_skew) {
        const char* const kNone = "0.000000";
        const std::string was = value_in_force(files, section, "xy_skew");
        const auto before = files;
        const bool set =
            set_option(files, section, {{ConfigEdit::Type::ADD_KEY, "xy_skew", kNone}});
        const auto written = rewrites(before, files);
        if (!set || written.empty() || config.read_only.count(written[0].path) ||
            macro_edit::managed_by_firmware(written[0].path, written[0].before)) {
            Outcome refused = refuse(Refusal::NotEditable, "[" + section + "] xy_skew");
            refused.by_value = true;
            return refused;
        }
        result.values.push_back({written[0].path, section, "xy_skew", was, kNone});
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
    change.section = plan.profile_section;
    change.files = plan.files;
    if (plan.skew)
        change.expected = {{plan.profile_section, "xy_skew", fmt::format("{:.6f}", *plan.skew)}};
    return change;
}

} // namespace helix::skew_save
