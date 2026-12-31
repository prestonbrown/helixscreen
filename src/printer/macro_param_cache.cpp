// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_param_cache.h"

#include "core/text_io.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "operation_patterns.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <string_view>

#include "hv/json.hpp"

namespace helix {

namespace {
/// Convert a string to lowercase in-place and return a reference.
std::string& to_lower_inplace(std::string& s) {
    s = helix::text_io::to_lower(s);
    return s;
}

bool is_identifier_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

size_t skip_space(std::string_view s, size_t pos) {
    while (pos < s.size() && is_space(s[pos])) {
        ++pos;
    }
    return pos;
}
} // namespace

PrinterStopCall find_printer_stop_call(std::string_view gcode_template) {
    static constexpr std::string_view NAME = "action_emergency_stop";
    PrinterStopCall call;
    for (size_t at = gcode_template.find(NAME); at != std::string_view::npos;
         at = gcode_template.find(NAME, at + NAME.size())) {
        if (at > 0 && is_identifier_char(gcode_template[at - 1])) {
            continue; // part of a longer name
        }
        size_t pos = skip_space(gcode_template, at + NAME.size());
        if (pos >= gcode_template.size() || gcode_template[pos] != '(') {
            continue; // named, not called
        }
        call.calls = true;

        pos = skip_space(gcode_template, pos + 1);
        if (pos >= gcode_template.size()) {
            return call;
        }
        const char quote = gcode_template[pos];
        if (quote != '"' && quote != '\'') {
            return call;
        }
        const size_t close = gcode_template.find(quote, pos + 1);
        if (close == std::string_view::npos) {
            return call;
        }
        const std::string_view literal = gcode_template.substr(pos + 1, close - pos - 1);
        if (literal.find('\\') != std::string_view::npos) {
            return call; // an escape is not a plain literal
        }
        const size_t after = skip_space(gcode_template, close + 1);
        if (after < gcode_template.size() && gcode_template[after] == ')') {
            call.message = std::string(literal);
        }
        return call;
    }
    return call;
}

bool template_sets_active_spool(std::string_view gcode_template) {
    const std::string upper = helix::text_io::to_upper(gcode_template);
    const auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    for (const std::string_view word : {"SET_ACTIVE_SPOOL", "SPOOLMAN_SET_ACTIVE_SPOOL"}) {
        for (size_t pos = upper.find(word); pos != std::string::npos;
             pos = upper.find(word, pos + 1)) {
            const size_t end = pos + word.size();
            const bool starts = pos == 0 || !is_word(upper[pos - 1]);
            const bool ends = end >= upper.size() || !is_word(upper[end]);
            if (starts && ends) {
                return true;
            }
        }
    }
    return false;
}

namespace {

bool is_word_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

/// Drop leading whitespace and `{% ... %}` / `{# ... #}` blocks.
std::string_view skip_jinja_prefix(std::string_view line) {
    for (;;) {
        const size_t start = line.find_first_not_of(" \t\r");
        if (start == std::string_view::npos) {
            return {};
        }
        line.remove_prefix(start);
        if (line.size() >= 2 && line[0] == '{' && (line[1] == '%' || line[1] == '#')) {
            const char closer[3] = {line[1], '}', '\0'};
            const size_t end = line.find(closer, 2);
            if (end == std::string_view::npos) {
                return {};
            }
            line.remove_prefix(end + 2);
            continue;
        }
        return line;
    }
}

/// How many `{% if %}` and `{% for %}` blocks upper-cased @p text opens, less those it closes.
int blocks_opened(std::string_view text) {
    int opened = 0;
    for (size_t at = text.find("{%"); at != std::string_view::npos; at = text.find("{%", at)) {
        at += 2;
        const size_t word = text.find_first_not_of(" \t-+", at);
        if (word == std::string_view::npos) {
            break;
        }
        size_t end = word;
        while (end < text.size() && is_word_char(text[end])) {
            ++end;
        }
        const std::string_view tag = text.substr(word, end - word);
        opened += static_cast<int>(tag == "IF" || tag == "FOR") -
                  static_cast<int>(tag == "ENDIF" || tag == "ENDFOR");
    }
    return opened;
}

/// The value of `key=` in an upper-cased command line, or empty.
std::string_view param_value(std::string_view upper_line, std::string_view key) {
    for (size_t pos = upper_line.find(key); pos != std::string_view::npos;
         pos = upper_line.find(key, pos + 1)) {
        if (pos > 0 && is_word_char(upper_line[pos - 1])) {
            continue;
        }
        const size_t value_start = pos + key.size();
        const size_t value_end = upper_line.find_first_of(" \t\r", value_start);
        return upper_line.substr(value_start, value_end == std::string_view::npos
                                                  ? std::string_view::npos
                                                  : value_end - value_start);
    }
    return {};
}

/// Whether an upper-cased template line sets a bed target above 0: nullopt when
/// it does not, else whether that target is a plain number.
std::optional<bool> bed_target(std::string_view command, std::string_view line) {
    std::string_view value;
    if (command == "M140" || command == "M190") {
        const size_t at = line.find_first_of("SR", command.size());
        if (at == std::string_view::npos) {
            return std::nullopt; // no target turns it off
        }
        value = helix::text_io::trim(line.substr(at + 1));
    } else if (command == "SET_HEATER_TEMPERATURE") {
        const std::string_view heater = param_value(line, "HEATER=");
        if (heater.find("HEATER_BED") == std::string_view::npos &&
            heater.find('{') == std::string_view::npos) {
            return std::nullopt;
        }
        value = param_value(line, "TARGET=");
    } else {
        return std::nullopt;
    }
    if (value.empty()) {
        return std::nullopt;
    }
    const auto number = helix::text_io::parse_leading<double>(value);
    if (number && *number == 0.0) {
        return std::nullopt;
    }
    return number.has_value();
}

} // namespace

TemplateTemperatureUse template_temperature_use(std::string_view gcode_template) {
    TemplateTemperatureUse use;
    const std::string upper = helix::text_io::to_upper(gcode_template);
    std::string_view rest = upper;
    int open_blocks = 0;
    while (!rest.empty()) {
        const size_t nl = rest.find('\n');
        const std::string_view whole = rest.substr(0, nl);
        const std::string_view line = skip_jinja_prefix(whole);
        const int blocks_here =
            open_blocks + blocks_opened(whole.substr(0, whole.size() - line.size()));
        open_blocks += blocks_opened(whole);
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);

        size_t word_end = 0;
        while (word_end < line.size() && is_word_char(line[word_end])) {
            ++word_end;
        }
        if (word_end == 0) {
            continue;
        }
        const std::string_view command = line.substr(0, word_end);
        use.commands.emplace_back(command);
        if (blocks_here <= 0) {
            use.always_run.emplace_back(command);
        }
        if (line.find('{') == std::string_view::npos) {
            use.commands_given_no_value.emplace(command);
        }
        if (line.find("RAWPARAMS") != std::string_view::npos) {
            use.commands_given_rawparams.emplace(command);
        }
        if (const auto target = bed_target(command, line)) {
            use.heats_bed = true;
            use.heats_bed_to_number = use.heats_bed_to_number || *target;
        }

        const char* kind = nullptr;
        std::string_view value;
        if (command == "SET_HEATER_TEMPERATURE") {
            kind = "heater ";
            value = param_value(line, "HEATER=");
        } else if (command == "SET_TEMPERATURE_FAN_TARGET") {
            kind = "temperature_fan ";
            value = param_value(line, "TEMPERATURE_FAN=");
        }
        if (kind && !value.empty()) {
            std::string name = value.find('{') != std::string_view::npos ? "*" : std::string(value);
            to_lower_inplace(name);
            use.targets.push_back(kind + name);
        }
    }
    return use;
}

MacroParamCache& MacroParamCache::instance() {
    static MacroParamCache cache;
    return cache;
}

void MacroParamCache::populate_from_configfile(
    const nlohmann::json& config, const std::unordered_set<std::string>& known_macros) {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.clear();
    populated_ = false;
    ++generation_;

    if (!config.is_object()) {
        spdlog::warn("[MacroParamCache] configfile.config is not an object");
        return;
    }

    static constexpr std::string_view PREFIX = "gcode_macro ";

    size_t config_count = 0;
    for (auto it = config.begin(); it != config.end(); ++it) {
        const auto& key = it.key();

        if (key.size() <= PREFIX.size() || key.compare(0, PREFIX.size(), PREFIX) != 0) {
            continue;
        }

        std::string macro_name_lower = key.substr(PREFIX.size());
        to_lower_inplace(macro_name_lower);

        const std::string gcode_template =
            json_util::read_field<std::string>(it.value(), "gcode").value_or("");
        std::string description =
            json_util::read_field<std::string>(it.value(), "description").value_or("");

        CachedMacroInfo info;
        info.description = std::move(description);
        PrinterStopCall stop = find_printer_stop_call(gcode_template);
        info.stops_printer = stop.calls;
        info.stop_message = std::move(stop.message);
        info.sets_active_spool = template_sets_active_spool(gcode_template);
        info.has_template = !gcode_template.empty();
        info.temperature_use = template_temperature_use(gcode_template);
        if (it.value().is_object()) {
            static constexpr std::string_view kVariablePrefix = "variable_";
            for (const auto& [field, value] : it.value().items()) {
                if (field.size() > kVariablePrefix.size() &&
                    field.compare(0, kVariablePrefix.size(), kVariablePrefix) == 0 &&
                    value.is_string()) {
                    info.variables[field.substr(kVariablePrefix.size())] = value.get<std::string>();
                }
            }
        }
        auto params = parse_macro_params(gcode_template);

        // Note: variable_* keys (Klipper SET_GCODE_VARIABLE state) are
        // intentionally NOT included. They are internal macro state, not
        // user-facing parameters. User params are already extracted from
        // the gcode template (params.NAME references) above.

        if (params.empty()) {
            info.knowledge = MacroParamKnowledge::KNOWN_NO_PARAMS;
        } else {
            info.knowledge = MacroParamKnowledge::KNOWN_PARAMS;
            info.params = std::move(params);
        }

        cache_[macro_name_lower] = std::move(info);
        ++config_count;
    }

    // Mark known macros not found in configfile as UNKNOWN
    size_t unknown_count = 0;
    for (const auto& macro : known_macros) {
        std::string lower = macro;
        to_lower_inplace(lower);
        if (cache_.find(lower) == cache_.end()) {
            cache_[lower] = CachedMacroInfo{MacroParamKnowledge::UNKNOWN, {}};
            ++unknown_count;
        }
    }

    populated_ = true;
    spdlog::debug("[MacroParamCache] Populated: {} entries from configfile, {} unknown macros",
                  config_count, unknown_count);
}

namespace {

/// `heater_generic chamber` and a bare `chamber` are both what HEATER=chamber sets.
std::string target_key(const std::string& full_name) {
    static constexpr std::string_view kFan = "temperature_fan ";
    std::string key;
    if (full_name.rfind(kFan, 0) == 0) {
        key = "temperature_fan " + full_name.substr(kFan.size());
    } else {
        key = "heater " + std::string(heater_short_name(full_name));
    }
    to_lower_inplace(key);
    return key;
}

constexpr int kMaxMacroCallDepth = 4;
/// Past this the callees go unread, which bed_use() reports as unreadable.
constexpr int kMaxBedCallDepth = 8;

std::optional<bool> sets_target(const std::unordered_map<std::string, CachedMacroInfo>& cache,
                                const std::string& macro, const std::string& key,
                                const std::string& any_key, int depth,
                                std::unordered_set<std::string>& visited) {
    const auto it = cache.find(macro);
    if (it == cache.end() || !it->second.has_template) {
        return std::nullopt;
    }
    const auto& use = it->second.temperature_use;
    for (const auto& target : use.targets) {
        if (target == key || target == any_key) {
            return true;
        }
    }
    bool unknown = false;
    if (depth < kMaxMacroCallDepth) {
        for (const auto& command : use.commands) {
            std::string callee = command;
            to_lower_inplace(callee);
            if (cache.find(callee) == cache.end() || !visited.insert(callee).second) {
                continue; // a Klipper command, or a macro already on this path
            }
            const auto r = sets_target(cache, callee, key, any_key, depth + 1, visited);
            if (r == std::optional<bool>(true)) {
                return true;
            }
            unknown = unknown || !r.has_value();
        }
    }
    return unknown ? std::nullopt : std::optional<bool>(false);
}

/// Whether @p macro, or a macro it calls, runs a command (upper-case) that @p matches. @p which
/// picks the commands that count: every one, or those that always run.
template <typename Match>
bool runs_command(
    const std::unordered_map<std::string, CachedMacroInfo>& cache, const std::string& macro,
    const Match& matches, int depth, std::unordered_set<std::string>& visited,
    std::vector<std::string> TemplateTemperatureUse::*which = &TemplateTemperatureUse::commands) {
    const auto it = cache.find(macro);
    if (it == cache.end()) {
        return false;
    }
    const auto& commands = it->second.temperature_use.*which;
    if (std::any_of(commands.begin(), commands.end(), matches)) {
        return true;
    }
    if (depth >= kMaxMacroCallDepth) {
        return false;
    }
    for (const auto& line_command : commands) {
        std::string callee = line_command;
        to_lower_inplace(callee);
        if (cache.find(callee) != cache.end() && visited.insert(callee).second &&
            runs_command(cache, callee, matches, depth + 1, visited, which)) {
            return true;
        }
    }
    return false;
}

/// Adds the parameters @p macro reads, and those of the macros it passes all of its own, to
/// @p params. @p always: every run gets here.
void add_call_params(const std::unordered_map<std::string, CachedMacroInfo>& cache,
                     const std::string& macro, bool always, int depth,
                     std::unordered_set<std::string>& visited, std::vector<MacroParam>& params) {
    const auto it = cache.find(macro);
    if (it == cache.end() || depth > kMaxMacroCallDepth || !visited.insert(macro).second) {
        return;
    }
    for (const MacroParam& p : it->second.params) {
        const bool known = std::any_of(params.begin(), params.end(), [&p](const MacroParam& have) {
            return have.name == p.name;
        });
        if (!known) {
            params.push_back(p);
            params.back().required = p.required && always;
        }
    }
    const auto& use = it->second.temperature_use;
    for (const std::string& command : use.commands_given_rawparams) {
        const bool runs = std::find(use.always_run.begin(), use.always_run.end(), command) !=
                          use.always_run.end();
        std::string callee = command;
        add_call_params(cache, to_lower_inplace(callee), always && runs, depth + 1, visited,
                        params);
    }
}

/// Adds what @p macro and the macros it calls do to the bed to @p use.
void add_bed_use(const std::unordered_map<std::string, CachedMacroInfo>& cache,
                 const std::string& macro, int depth, std::unordered_set<std::string>& visited,
                 MacroBedUse& use) {
    const auto it = cache.find(macro);
    if (it == cache.end() || !it->second.has_template || depth > kMaxBedCallDepth) {
        use.kind = MacroBedUse::Kind::Unreadable;
        return;
    }
    const TemplateTemperatureUse& own = it->second.temperature_use;
    use.heats = use.heats || own.heats_bed;
    use.fixed = use.fixed || own.heats_bed_to_number;
    for (const std::string& command : own.commands) {
        std::string callee = command;
        to_lower_inplace(callee);
        if (cache.find(callee) == cache.end() || !visited.insert(callee).second) {
            continue;
        }
        MacroBedUse called;
        called.kind = MacroBedUse::Kind::Known;
        add_bed_use(cache, callee, depth + 1, visited, called);
        if (called.kind != MacroBedUse::Kind::Known) {
            use.kind = called.kind;
        }
        use.heats = use.heats || called.heats;
        use.fixed = use.fixed || called.fixed ||
                    (called.heats && own.commands_given_no_value.count(command) > 0);
    }
}

} // namespace

MacroBedUse MacroParamCache::bed_use(const std::string& command) const {
    std::lock_guard<std::mutex> lock(mutex_);
    MacroBedUse use;
    if (!populated_) {
        return use;
    }
    std::string macro = command;
    to_lower_inplace(macro);
    const auto it = cache_.find(macro);
    if (it == cache_.end()) {
        use.kind = MacroBedUse::Kind::NotAMacro;
        return use;
    }
    use.kind = MacroBedUse::Kind::Known;
    for (const MacroParam& param : it->second.params) {
        use.params.insert(helix::text_io::to_upper(param.name));
    }
    std::unordered_set<std::string> visited{macro};
    add_bed_use(cache_, macro, 0, visited, use);
    return use;
}

bool MacroParamCache::macro_runs(const std::string& macro_name, const std::string& command) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string macro = macro_name;
    to_lower_inplace(macro);
    std::unordered_set<std::string> visited{macro};
    const std::string wanted = helix::text_io::to_upper(command);
    return runs_command(
        cache_, macro, [&wanted](const std::string& run) { return run == wanted; }, 0, visited);
}

bool MacroParamCache::macro_purges(const std::string& macro_name) const {
    const auto purges = [](const std::string& run) {
        const OperationKeyword* keyword = find_keyword(run);
        return keyword && keyword->category == OperationCategory::PURGE_LINE;
    };
    std::lock_guard<std::mutex> lock(mutex_);
    std::string macro = macro_name;
    to_lower_inplace(macro);
    std::unordered_set<std::string> visited{macro};
    return runs_command(cache_, macro, purges, 0, visited, &TemplateTemperatureUse::always_run);
}

std::optional<bool> MacroParamCache::macro_homes(const std::string& macro_name) const {
    if (macro_runs(macro_name, "G28")) {
        return true;
    }
    return bed_use(macro_name).kind == MacroBedUse::Kind::Known ? std::optional<bool>(false)
                                                                : std::nullopt;
}

std::set<std::string> MacroParamCache::macros_running(const std::string& command) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string wanted = helix::text_io::to_upper(command);
    const auto matches = [&wanted](const std::string& run) { return run == wanted; };
    std::set<std::string> names;
    for (const auto& [name, info] : cache_) {
        std::unordered_set<std::string> visited{name};
        if (runs_command(cache_, name, matches, 0, visited)) {
            names.insert(helix::text_io::to_upper(name));
        }
    }
    return names;
}

std::optional<bool> MacroParamCache::macro_sets_target(const std::string& macro_name,
                                                       const std::string& target_full_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string macro = macro_name;
    to_lower_inplace(macro);
    const std::string key = target_key(target_full_name);
    const std::string any_key = key.substr(0, key.find(' ') + 1) + "*";
    std::unordered_set<std::string> visited{macro};
    return sets_target(cache_, macro, key, any_key, 0, visited);
}

std::map<std::string, std::string> MacroParamCache::printer_stop_commands() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<std::string, std::string> commands;
    for (const auto& [name, info] : cache_) {
        if (!info.stops_printer) {
            continue;
        }
        std::string upper = name;
        upper = helix::text_io::to_upper(upper);
        commands.emplace(std::move(upper), info.stop_message);
    }
    return commands;
}

bool MacroParamCache::is_populated() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return populated_;
}

uint64_t MacroParamCache::generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}

CachedMacroInfo MacroParamCache::get(const std::string& macro_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string lower = macro_name;
    to_lower_inplace(lower);

    auto it = cache_.find(lower);
    if (it != cache_.end()) {
        return it->second;
    }
    return CachedMacroInfo{MacroParamKnowledge::UNKNOWN, {}};
}

std::vector<MacroParam> MacroParamCache::call_params(const std::string& macro_name) const {
    std::string lower = macro_name;
    to_lower_inplace(lower);
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<MacroParam> params;
    std::unordered_set<std::string> visited;
    add_call_params(cache_, lower, true, 0, visited, params);
    return params;
}

bool MacroParamCache::has_macro(const std::string& macro_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string lower = macro_name;
    to_lower_inplace(lower);
    // Every entry in cache_ comes from either configfile or known_macros —
    // both signal the macro is registered with Klipper. The UNKNOWN tag means
    // "no params parsed"; it still indicates the macro exists.
    return cache_.find(lower) != cache_.end();
}

void MacroParamCache::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.clear();
    populated_ = false;
    ++generation_;
    spdlog::debug("[MacroParamCache] Cache cleared");
}

} // namespace helix
