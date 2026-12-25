// SPDX-License-Identifier: GPL-3.0-or-later
#include "build_plate.h"

#include "core/gcode_params.h"
#include "core/text_io.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>
#include <lvgl.h>
#include <utility>

namespace helix::build_plate {

namespace tio = helix::text_io;

namespace {

/// How far a plate's temperature may sit from the file's own and still be
/// believed: slicers write a built-in default for a plate a profile never set.
constexpr double kMaxStepC = 30.0;

struct PlateRow {
    Plate plate;
    const char* name;        ///< in running text; translated where shown
    const char* short_name;  ///< on a button
    const char* slicer_name; ///< `curr_bed_type`
    const char* temp_key;    ///< the settings key of the later layers; the first adds a suffix
};

// clang-format off
constexpr PlateRow kPlates[] = {
    {Plate::SmoothPei,    TR_NOOP("Smooth PEI Plate"),    TR_NOOP("Smooth PEI"),    "High Temp Plate",     "hot_plate_temp"},
    {Plate::TexturedPei,  TR_NOOP("Textured PEI Plate"),  TR_NOOP("Textured PEI"),  "Textured PEI Plate",  "textured_plate_temp"},
    {Plate::SmoothCool,   TR_NOOP("Smooth Cool Plate"),   TR_NOOP("Smooth Cool"),   "Cool Plate",          "cool_plate_temp"},
    {Plate::TexturedCool, TR_NOOP("Textured Cool Plate"), TR_NOOP("Textured Cool"), "Textured Cool Plate", "textured_cool_plate_temp"},
    {Plate::SuperTack,    TR_NOOP("SuperTack Plate"),     TR_NOOP("SuperTack"),     "Supertack Plate",     "supertack_plate_temp"},
    {Plate::Engineering,  TR_NOOP("Engineering Plate"),   TR_NOOP("Engineering"),   "Engineering Plate",   "eng_plate_temp"},
};
// clang-format on

constexpr std::string_view kFirstLayerSuffix = "_initial_layer";

const PlateRow* row_of(Plate plate) {
    for (const PlateRow& row : kPlates) {
        if (row.plate == plate) {
            return &row;
        }
    }
    return nullptr;
}

std::vector<double> temps_from(std::string_view value) {
    std::vector<double> out;
    for (std::string_view token : tio::lines(value, ',')) {
        out.push_back(tio::parse_double(tio::trim(token)).value_or(0.0));
    }
    return out;
}

bool contains(std::string_view text, std::string_view word) {
    return text.find(word) != std::string_view::npos;
}

struct Token {
    std::string upper;
    size_t pos = 0;
};

/// The line's words ahead of its comment; a quoted value is part of its word,
/// spaces included. Empty where Klipper may split it another way: an open quote,
/// a backslash, a comment character or `*` inside quotes, or a `#` comment.
std::vector<Token> tokens_of(std::string_view line) {
    const size_t comment = gcode::gcode_comment_pos(line);
    if (comment != std::string_view::npos && line[comment] == '#') {
        return {}; // a macro call ends here, an M140 does not
    }
    const std::string_view code = line.substr(0, comment);
    std::vector<Token> out;
    size_t pos = 0;
    while ((pos = code.find_first_not_of(" \t\r\n", pos)) != std::string_view::npos) {
        char quote = '\0';
        size_t end = pos;
        for (; end < code.size(); ++end) {
            const char c = code[end];
            if (quote != '\0') {
                if (contains("\\;#*", code.substr(end, 1))) {
                    return {};
                }
                quote = c == quote ? '\0' : quote;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (contains(" \t\r\n", code.substr(end, 1))) {
                break;
            }
        }
        if (quote != '\0') {
            return {};
        }
        out.push_back({tio::to_upper(code.substr(pos, end - pos)), pos});
        pos = end;
    }
    return out;
}

bool klipper_bed_command(std::string_view command) {
    return command == "M140" || command == "M190" || command == "SET_HEATER_TEMPERATURE";
}

/// A command whose arguments may name something called bed without heating it.
bool never_heats(std::string_view command) {
    return command == "SET_PIN" || command == "SET_LED" || command == "SET_FAN_SPEED";
}

/// Where a line sets the bed: its value's place in the text.
struct BedSetting {
    std::string command; ///< upper-case
    std::string param;   ///< upper-case: "BED_TEMP", "TARGET", or "S"
    double value = 0.0;
    size_t pos = 0;
    size_t len = 0;
};

struct ReadLine {
    enum class Kind {
        Sets,      ///< sets one bed target
        NamesOnly, ///< the command's own name holds BED: what it does is its macro's to say
        Harmless,
        Unknown,
    };
    Kind kind = Kind::Unknown;
    BedSetting setting;
};

ReadLine read_line(std::string_view line) {
    const std::vector<Token> words = tokens_of(line);
    if (words.empty()) {
        return {};
    }
    const std::string& command = words.front().upper;
    const auto sets = [&](const std::string& param, const Token& word,
                          size_t value_at) -> ReadLine {
        const auto value = tio::parse_double(std::string_view(word.upper).substr(value_at));
        if (!value || !std::isfinite(*value) || *value < 0.0) {
            return {};
        }
        return {ReadLine::Kind::Sets,
                {command, param, *value, word.pos + value_at, word.upper.size() - value_at}};
    };

    if (command == "M140" || command == "M190") {
        // M190 R waits for a cooling bed on some firmwares, so S alone is understood.
        return words.size() == 2 && words[1].upper[0] == 'S' ? sets("S", words[1], 1) : ReadLine{};
    }
    if (command.rfind("M140", 0) == 0 || command.rfind("M190", 0) == 0) {
        return {}; // `M190S55` runs as M190 S55: Klipper splits it at the letters
    }
    if (command == "SET_HEATER_TEMPERATURE") {
        const Token* target = nullptr;
        bool bed = false;
        for (size_t i = 1; i < words.size(); ++i) {
            if (words[i].upper == "HEATER=HEATER_BED" && !bed) {
                bed = true;
            } else if (words[i].upper.rfind("TARGET=", 0) == 0 && target == nullptr) {
                target = &words[i];
            } else {
                return {};
            }
        }
        return bed && target != nullptr ? sets("TARGET", *target, 7) : ReadLine{};
    }
    if (never_heats(command)) {
        return {ReadLine::Kind::Harmless, {}};
    }

    const bool mesh = command.rfind("BED_MESH_", 0) == 0;
    ReadLine found{mesh ? ReadLine::Kind::Harmless : ReadLine::Kind::NamesOnly, {}};
    for (size_t i = 1; i < words.size(); ++i) {
        const std::string_view word = words[i].upper;
        const std::string_view key = word.substr(0, word.find('='));
        if (mesh) {
            // A mesh profile may be called anything; only a temperature matters.
            if (contains(key, "TEMP") || key == "BED") {
                return {};
            }
            continue;
        }
        if (!contains(word, "BED")) {
            continue;
        }
        const bool temperature = key.size() < word.size() &&
                                 (key == "BED" || key == "BED_TEMP" || key == "BED_TEMPERATURE");
        if (!temperature || found.kind == ReadLine::Kind::Sets) {
            return {};
        }
        found = sets(std::string(key), words[i], key.size() + 1);
        if (found.kind != ReadLine::Kind::Sets) {
            return {};
        }
    }
    return found;
}

/// The one value every used filament has in @p per_tool; nullopt when they
/// differ or one is missing.
std::optional<double> agreed(const std::vector<double>& per_tool, const std::set<int>& tools) {
    std::optional<double> value;
    const auto take = [&](double v) {
        if (value && *value != v) {
            return false;
        }
        value = v;
        return true;
    };
    if (tools.empty()) {
        for (const double v : per_tool) {
            if (!take(v)) {
                return std::nullopt;
            }
        }
        return value;
    }
    for (const int tool : tools) {
        if (tool < 0 || static_cast<size_t>(tool) >= per_tool.size() ||
            !take(per_tool[static_cast<size_t>(tool)])) {
            return std::nullopt;
        }
    }
    return value;
}

std::optional<BedTemps> agreed_temps(const FilePlate& file, Plate plate,
                                     const std::set<int>& tools) {
    const FilePlate::PerFilament& t = file.temps[static_cast<size_t>(plate)];
    const auto first = agreed(t.first, tools);
    const auto rest = agreed(t.rest, tools);
    if (!first || !rest || *first <= 0.0 || *rest <= 0.0) {
        return std::nullopt;
    }
    return BedTemps{*first, *rest};
}

/// Whether two of the used filaments ask for different bed temperatures.
bool differ(const std::vector<double>& per_tool, const std::set<int>& tools) {
    std::set<double> seen;
    for (size_t i = 0; i < per_tool.size(); ++i) {
        if (per_tool[i] > 0.0 && (tools.empty() || tools.count(static_cast<int>(i)) > 0)) {
            seen.insert(per_tool[i]);
        }
    }
    return seen.size() > 1;
}

/// Whether every used filament prints at the same bed temperatures on both plates.
bool same_temps(const FilePlate& file, Plate a, Plate b, const std::set<int>& tools) {
    const FilePlate::PerFilament& ta = file.temps[static_cast<size_t>(a)];
    const FilePlate::PerFilament& tb = file.temps[static_cast<size_t>(b)];
    const auto same = [&tools](const std::vector<double>& x, const std::vector<double>& y) {
        if (tools.empty()) {
            return !x.empty() && x == y;
        }
        return std::all_of(tools.begin(), tools.end(), [&](int tool) {
            const auto i = static_cast<size_t>(tool);
            return tool >= 0 && i < x.size() && i < y.size() && x[i] == y[i];
        });
    };
    return same(ta.first, tb.first) && same(ta.rest, tb.rest);
}

bool start_macro_name(const std::string& command) {
    return contains(command, "PRINT_START") || contains(command, "START_PRINT");
}

const char* route_reason(EditRoute route) {
    switch (route) {
    case EditRoute::PluginMissing:
        return "the HelixPrint plugin is not installed";
    case EditRoute::StillReading:
        return "the plugin has not finished reading the file";
    case EditRoute::Plugin:
    case EditRoute::None:
        break;
    }
    return "this start cannot carry edits";
}

/// The change to @p wanted, or why there is none, noted in @p out.
std::pair<std::optional<BedChange>, std::string> plan_change(const Inputs& in, Check& out) {
    const std::optional<BedTemps>& sliced = out.sliced;
    const std::optional<BedTemps>& wanted = out.wanted;
    const auto no = [&out](std::string why, NoChange told = NoChange::Other) {
        out.why = told;
        return std::make_pair(std::optional<BedChange>{}, std::move(why));
    };
    // A command of the file's own that heats as it likes; a plain bed command
    // is not one the user could do anything about.
    const auto no_macro = [&](std::string why, const std::string& command) {
        if (klipper_bed_command(command)) {
            return no(std::move(why));
        }
        out.macro = command;
        return no(std::move(why), NoChange::MacroBed);
    };
    // First what neither installing the plugin nor waiting for it would change.
    if (in.remap_rewrites_file) {
        return no("a filament mapping rewrites the same file", NoChange::Mapping);
    }
    if (!sliced || !wanted) {
        bool mixed = false;
        for (const Plate plate : {*out.file_plate, out.on_printer}) {
            const FilePlate::PerFilament& t = in.file.temps[static_cast<size_t>(plate)];
            mixed = mixed || differ(t.first, in.tools_used) || differ(t.rest, in.tools_used);
        }
        return no("the filaments used do not share one believable temperature",
                  mixed ? NoChange::FilamentsDiffer : NoChange::Other);
    }
    if (!in.max_bed_temp) {
        return no("the bed's limit is unknown");
    }
    if (wanted->first > *in.max_bed_temp || wanted->rest > *in.max_bed_temp) {
        return no("past the bed's limit", NoChange::BedLimit);
    }
    if (in.edit_route != EditRoute::Plugin) {
        return no(route_reason(in.edit_route),
                  in.edit_route == EditRoute::PluginMissing  ? NoChange::PluginMissing
                  : in.edit_route == EditRoute::StillReading ? NoChange::StillReading
                                                             : NoChange::Other);
    }
    if (!in.scan || !in.scan->complete) {
        return no("no complete record of the file's bed lines");
    }
    // Without layers there is no telling a first-layer line from a later one.
    if (in.scan->layer_count <= 0) {
        return no("the file marks no layers");
    }

    BedChange change;
    change.temps = *wanted;
    std::set<std::string> handled;
    int first_lines = 0;
    int later_lines = 0;
    for (const BedLine& line : in.scan->lines) {
        const std::string where = fmt::format("line {}: ", line.line_number);
        const ReadLine read = read_line(line.text);
        if (read.kind == ReadLine::Kind::Harmless || read.kind == ReadLine::Kind::NamesOnly) {
            continue; // a NamesOnly command is judged with the file's other commands
        }
        if (read.kind == ReadLine::Kind::Unknown) {
            return no(where + "names the bed in a way not understood");
        }
        const BedSetting& s = read.setting;
        const MacroBedUse use = in.macro_use ? in.macro_use(s.command) : MacroBedUse{};
        const bool own = use.kind == MacroBedUse::Kind::NotAMacro && klipper_bed_command(s.command);
        if (!own &&
            (use.kind != MacroBedUse::Kind::Known || use.fixed || use.params.count(s.param) == 0)) {
            const char* why = use.kind != MacroBedUse::Kind::Known ? " cannot be read"
                              : use.fixed ? " sets a bed temperature of its own"
                                          : " does not read the parameter";
            return no_macro(where + s.command + why, s.command);
        }
        if (s.value == 0.0) {
            if (!klipper_bed_command(s.command)) {
                return no_macro(where + "a macro given no bed temperature may choose one",
                                s.command);
            }
            continue; // off stays off
        }
        handled.insert(s.command);
        const bool later = line.layer >= 2;
        (later ? later_lines : first_lines) += 1;
        if (s.value != (later ? sliced->rest : sliced->first)) {
            return no(where + "is not the temperature the slicer lists for its plate");
        }
        const double to = later ? wanted->rest : wanted->first;
        if (to != s.value) {
            change.edits.push_back({line.line_number, line.text, s.value, to});
        }
    }
    // Ahead of the missing lines: a macro that heats on its own is why they are missing.
    for (const std::string& command : in.scan->commands) {
        if (handled.count(command) > 0 || klipper_bed_command(command)) {
            continue;
        }
        const MacroBedUse use = in.macro_use ? in.macro_use(command) : MacroBedUse{};
        // `N12 START_PRINT ...`: the word after a line number is what runs.
        const bool numbered =
            command.size() > 1 && command[0] == 'N' && command[1] >= '0' && command[1] <= '9';
        const bool unread = numbered || use.kind == MacroBedUse::Kind::Unreadable ||
                            (use.kind == MacroBedUse::Kind::NotAMacro &&
                             (start_macro_name(command) ||
                              (contains(command, "BED") && command.rfind("BED_MESH_", 0) != 0)));
        if (unread) {
            // A line number is not a name anyone would recognize.
            return numbered ? no(command + " cannot be read")
                            : no_macro(command + " cannot be read", command);
        }
        if (use.kind == MacroBedUse::Kind::Known && use.heats) {
            return no_macro(command + " heats the bed by itself", command);
        }
    }

    if (first_lines == 0) {
        return no("nothing sets the bed for the first layer");
    }
    const bool steps = sliced->first != sliced->rest || wanted->first != wanted->rest;
    if (steps && later_lines == 0) {
        return no("nothing sets the bed after the first layer");
    }
    // With one temperature for the whole file, a second later line can be another
    // object's first layer, and nothing in the file tells them apart.
    if (steps && sliced->first == sliced->rest && later_lines > 1) {
        return no("several later lines, and the file does not tell their layers apart");
    }
    if (change.edits.empty()) {
        return no("no line to change");
    }
    return {std::move(change), {}};
}

} // namespace

std::string plate_name(Plate plate) {
    const PlateRow* row = row_of(plate);
    return row ? lv_tr(row->name) : std::string();
}

std::string plate_short_name(Plate plate) {
    const PlateRow* row = row_of(plate);
    return row ? lv_tr(row->short_name) : std::string();
}

std::optional<Plate> plate_from_slicer(std::string_view slicer_name) {
    for (const PlateRow& row : kPlates) {
        if (tio::equals_ignore_case(slicer_name, row.slicer_name)) {
            return row.plate;
        }
    }
    return std::nullopt;
}

bool read_plate_setting(FilePlate& file, std::string_view key, std::string_view value) {
    value = tio::trim(value);
    if (key == "curr_bed_type") {
        file.slicer_name = std::string(value);
        return true;
    }
    if (key == "support_multi_bed_types") {
        file.chosen = value == "1";
        return true;
    }
    for (const PlateRow& row : kPlates) {
        const std::string_view temp_key = row.temp_key;
        if (key.substr(0, temp_key.size()) != temp_key) {
            continue;
        }
        FilePlate::PerFilament& temps = file.temps[static_cast<size_t>(row.plate)];
        const std::string_view suffix = key.substr(temp_key.size());
        if (suffix.empty()) {
            temps.rest = temps_from(value);
            return true;
        }
        if (suffix == kFirstLayerSuffix) {
            temps.first = temps_from(value);
            return true;
        }
    }
    return false;
}

std::optional<std::string> with_bed_target(const std::string& recorded, const std::string& edited,
                                           double from, double to) {
    const ReadLine read = read_line(recorded);
    if (read.kind != ReadLine::Kind::Sets || read.setting.value != from) {
        return std::nullopt;
    }
    const BedSetting& s = read.setting;
    const std::string key = s.param == "S" ? s.param : s.param + "=";
    const std::string value = tio::to_upper(std::string_view(recorded).substr(s.pos, s.len));

    const std::vector<Token> words = tokens_of(edited);
    if (words.empty() || words.front().upper != s.command) {
        return std::nullopt;
    }
    const Token* target = nullptr;
    for (size_t i = 1; i < words.size(); ++i) {
        if (words[i].upper.rfind(key, 0) != 0) {
            continue;
        }
        if (target != nullptr || words[i].upper != key + value) {
            return std::nullopt; // set twice, or no longer to the recorded value
        }
        target = &words[i];
    }
    if (target == nullptr) {
        return std::nullopt;
    }
    std::string out = edited;
    out.replace(target->pos + key.size(), value.size(), fmt::format("{:g}", to));
    return out;
}

Check check(const Inputs& in) {
    Check out;
    if (in.on_printer == Plate::NotSet || !in.file.known()) {
        return out;
    }
    out.on_printer = in.on_printer;
    out.file_plate = plate_from_slicer(in.file.slicer_name);
    if (out.file_plate == in.on_printer) {
        return out;
    }
    out.other_plate = true;
    if (!out.file_plate) {
        out.file_plate_name = in.file.slicer_name;
        out.temps_differ = true;
        out.no_change_reason = "a plate this screen does not know";
        return out;
    }
    out.file_plate_name = plate_name(*out.file_plate);
    out.temps_differ = !same_temps(in.file, *out.file_plate, in.on_printer, in.tools_used);
    if (!out.temps_differ) {
        return out;
    }
    out.sliced = agreed_temps(in.file, *out.file_plate, in.tools_used);
    out.wanted = agreed_temps(in.file, in.on_printer, in.tools_used);
    if (out.sliced && out.wanted &&
        (std::fabs(out.wanted->first - out.sliced->first) > kMaxStepC ||
         std::fabs(out.wanted->rest - out.sliced->rest) > kMaxStepC)) {
        out.wanted.reset();
    }
    auto [change, why] = plan_change(in, out);
    out.change = std::move(change);
    out.no_change_reason = std::move(why);
    return out;
}

std::string mismatch_text(const Check& check) {
    return fmt::format(fmt::runtime(lv_tr("Sliced for {0}. {1} is on the printer.")),
                       check.file_plate_name, plate_name(check.on_printer));
}

} // namespace helix::build_plate
