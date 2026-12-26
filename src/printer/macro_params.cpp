// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_params.h"

#include "core/text_io.h"
#include "helix_regex.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <string_view>

using namespace helix;

namespace {

/// @p rest up to the parenthesis that closes the one before it, so nested calls and
/// quoted parentheses stay whole. nullopt when it never closes.
std::optional<std::string_view> to_closing_parenthesis(std::string_view rest) {
    int depth = 0;
    char quote = '\0';
    for (size_t i = 0; i < rest.size(); ++i) {
        const char c = rest[i];
        if (quote != '\0') {
            if (c == '\\') {
                ++i; // the escaped character cannot close the string
            } else if (c == quote) {
                quote = '\0';
            }
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')') {
            if (depth == 0) {
                return rest.substr(0, i);
            }
            --depth;
        }
    }
    return std::nullopt;
}

/// The argument of a `|default(...)` filter that directly opens @p rest.
/// nullopt when no such filter follows, or its parenthesis never closes.
std::optional<std::string_view> default_filter_argument(std::string_view rest) {
    static constexpr std::string_view KEYWORD = "default";

    rest = helix::text_io::trim(rest);
    if (rest.empty() || rest.front() != '|') {
        return std::nullopt;
    }
    rest = helix::text_io::trim(rest.substr(1));
    if (rest.substr(0, KEYWORD.size()) != KEYWORD) {
        return std::nullopt;
    }
    rest = helix::text_io::trim(rest.substr(KEYWORD.size()));
    if (rest.empty() || rest.front() != '(') {
        return std::nullopt;
    }
    return to_closing_parenthesis(rest.substr(1));
}

/// One quoted string: opens and closes with the same quote, never closing early.
bool is_quoted_string(std::string_view text) {
    if (text.size() < 2) {
        return false;
    }
    const char quote = text.front();
    if ((quote != '\'' && quote != '"') || text.back() != quote) {
        return false;
    }
    for (size_t i = 1; i + 1 < text.size(); ++i) {
        if (text[i] == '\\') {
            if (i + 2 == text.size()) {
                return false; // the closing quote is escaped
            }
            ++i;
        } else if (text[i] == quote) {
            return false;
        }
    }
    return true;
}

MacroDefaultKind classify_default(std::string_view text) {
    static const helix::Regex number_re(R"(^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$)");
    static constexpr std::string_view kKeywords[] = {"true",  "True", "false",
                                                     "False", "none", "None"};

    if (text.empty() || is_quoted_string(text) || helix::regex_match(text, number_re)) {
        return MacroDefaultKind::Literal;
    }
    for (std::string_view keyword : kKeywords) {
        if (text == keyword) {
            return MacroDefaultKind::Literal;
        }
    }
    return MacroDefaultKind::Expression;
}

// What leaving a parameter out does to the template that reads it

/// What one place that reads a value says about running without it.
enum class Read {
    Tolerates, ///< nothing: it reads as empty there
    Guards,    ///< the template handles a missing value
    Fails,     ///< Jinja or the command it goes to raises an error
};

bool is_word(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

bool starts_with(std::string_view text, std::string_view start) {
    return text.substr(0, start.size()) == start;
}

/// The word @p text ends with, or opens with; empty when it does not.
std::string_view last_word(std::string_view text) {
    size_t at = text.size();
    while (at > 0 && is_word(text[at - 1])) {
        --at;
    }
    return text.substr(at);
}
std::string_view first_word(std::string_view text) {
    size_t end = 0;
    while (end < text.size() && is_word(text[end])) {
        ++end;
    }
    return text.substr(0, end);
}

/// Whether @p text opens with the end of a tag, `%}` or `}`, trimming (`-%}`) or not.
bool closes_tag(std::string_view text) {
    if (!text.empty() && (text.front() == '-' || text.front() == '+')) {
        text.remove_prefix(1);
    }
    return starts_with(text, "%}") || starts_with(text, "}");
}

/// What the read between @p before and @p after does when the value is missing.
Read read_of(std::string_view before, std::string_view after) {
    after = helix::text_io::trim(after);
    before = helix::text_io::trim(before);
    if (!after.empty() && after.front() == '|') {
        const std::string_view filter = first_word(helix::text_io::trim(after.substr(1)));
        if (filter == "default" || filter == "d") {
            return Read::Guards;
        }
        return filter == "int" || filter == "float" || filter == "round" || filter == "abs"
                   ? Read::Fails
                   : Read::Tolerates;
    }
    const std::string_view next = first_word(after);
    if (next == "is" || next == "or" || next == "if" || next == "else") {
        return Read::Guards;
    }
    if (starts_with(after, "=") && !starts_with(after, "==")) {
        return Read::Guards; // set again, to a value of the macro's own
    }
    const bool closes = closes_tag(after);
    if (!closes && !after.empty() &&
        std::string_view("+-*/<>").find(after.front()) != std::string_view::npos) {
        return Read::Fails;
    }
    while (!before.empty() && before.back() == '(') {
        before = helix::text_io::trim(before.substr(0, before.size() - 1));
    }
    const std::string_view previous = last_word(before);
    if (previous == "if" || previous == "elif" || previous == "not" || previous == "and" ||
        previous == "or") {
        // A comparison only looks at the value: it does not protect the reads after it.
        return closes || next == "and" || (!after.empty() && after.front() == ')')
                   ? Read::Guards
                   : Read::Tolerates;
    }
    if (closes && before.size() >= 2 && before.back() == '{') {
        // S{params.X} and NAME={params.X} send a command with no value; in the middle of
        // a message it is only a gap.
        const char glued = before[before.size() - 2];
        return is_word(glued) || glued == '=' ? Read::Fails : Read::Tolerates;
    }
    return Read::Tolerates;
}

/// The variable `{% set NAME = @p value %}` gives the value to unchanged, or empty.
std::string_view copied_to(std::string_view before, std::string_view after) {
    before = helix::text_io::trim(before);
    if (!closes_tag(helix::text_io::trim(after)) || before.empty() || before.back() != '=') {
        return {};
    }
    before = helix::text_io::trim(before.substr(0, before.size() - 1));
    const std::string_view name = last_word(before);
    before = helix::text_io::trim(before.substr(0, before.size() - name.size()));
    return last_word(before) == "set" ? name : std::string_view{};
}

/// The words that open a block whose body may not run.
bool opens_block(std::string_view word) {
    return word == "if" || word == "for" || word == "macro" || word == "call" || word == "filter" ||
           word == "raw";
}

/// Whether the read at @p at of @p text happens on every run: outside every block, in a tag
/// that has no part it can skip. False when that cannot be told.
bool always_runs(std::string_view text, size_t at) {
    int depth = 0;
    size_t tag = std::string_view::npos;
    for (size_t open = text.find("{%"); open != std::string_view::npos && open < at;
         open = text.find("{%", open + 2)) {
        const size_t close = text.find("%}", open);
        if (close == std::string_view::npos || close > at) {
            tag = open;
            break;
        }
        std::string_view body = text.substr(open + 2, close - open - 2);
        if (!body.empty() && (body.front() == '-' || body.front() == '+')) {
            body.remove_prefix(1);
        }
        const std::string_view word = first_word(helix::text_io::trim(body));
        if (opens_block(word)) {
            ++depth;
        } else if (starts_with(word, "end") && opens_block(word.substr(3))) {
            --depth;
        }
    }
    if (depth != 0) {
        return false;
    }
    const bool statement = tag != std::string_view::npos;
    if (!statement) {
        tag = text.rfind('{', at);
        const size_t closed = text.rfind('}', at);
        if (tag == std::string_view::npos || (closed != std::string_view::npos && closed > tag) ||
            starts_with(text.substr(tag), "{#")) {
            return false;
        }
    }
    const size_t end = text.find(statement ? "%}" : "}", at);
    if (end == std::string_view::npos) {
        return false;
    }
    std::string_view body = text.substr(tag + 1, end - tag - 1);
    bool first = true;
    while (!body.empty()) {
        if (!is_word(body.front())) {
            body.remove_prefix(1);
            continue;
        }
        const std::string_view word = first_word(body);
        if (word == "and" || word == "or" || word == "else" || (word == "if" && !first)) {
            return false;
        }
        first = false;
        body.remove_prefix(word.size());
    }
    return true;
}

/// Whether the read before @p after is worked on by Jinja itself, which has no answer for a
/// missing value. A value only handed to a command may still be taken when it is empty.
bool computes_with(std::string_view after) {
    after = helix::text_io::trim(after);
    return !after.empty() && !closes_tag(after) &&
           std::string_view("|+-*/<>").find(after.front()) != std::string_view::npos;
}

struct Reads {
    bool guarded = false;
    bool fails = false;
    bool surely = false;           ///< one of the failing reads happens on every run
    bool refused_by_macro = false; ///< the template raises its own error without it

    void add(Read read) {
        guarded = guarded || read == Read::Guards;
        fails = fails || read == Read::Fails;
    }
    /// The read at @p at of @p text, which goes on at @p end. @p sure: what gave the value
    /// its name ran too.
    void add(std::string_view text, size_t at, size_t end, bool sure) {
        const Read read = read_of(text.substr(0, at), text.substr(end));
        add(read);
        surely = surely || (sure && read == Read::Fails && computes_with(text.substr(end)) &&
                            always_runs(text, at));
    }
    [[nodiscard]] bool wanted() const {
        return refused_by_macro || (fails && !guarded);
    }
    [[nodiscard]] bool required() const {
        return refused_by_macro || (surely && !guarded);
    }
};

/// Adds every read of the Jinja variable @p name after @p from. @p sure: it is always set.
void add_variable_reads(std::string_view text, size_t from, std::string_view name, bool sure,
                        Reads& reads) {
    for (size_t at = text.find(name, from); at != std::string_view::npos;
         at = text.find(name, at + name.size())) {
        const size_t end = at + name.size();
        const bool whole = (at == 0 || (!is_word(text[at - 1]) && text[at - 1] != '.')) &&
                           (end == text.size() || !is_word(text[end]));
        const size_t open = text.rfind('{', at);
        const size_t close = text.rfind('}', at);
        const bool in_tag =
            open != std::string_view::npos && (close == std::string_view::npos || close < open);
        if (whole && in_tag) {
            reads.add(text, at, end, sure);
        }
    }
}

/// Whether the `'NAME' in params` test at @p at of @p text, up to @p end, is a whole negated
/// condition and its branch raises an error: the macro's own way of requiring a parameter.
bool raises_when_missing(std::string_view text, size_t at, size_t end) {
    const std::string_view after = text.substr(end);
    std::string_view before = helix::text_io::trim(text.substr(0, at));
    bool negated = text.substr(at, end - at).find("not") != std::string_view::npos;
    if (last_word(before) == "not") {
        negated = true;
        before = helix::text_io::trim(before.substr(0, before.size() - 3));
    }
    const size_t body = after.find("%}");
    if (!negated || last_word(before) != "if" || !closes_tag(helix::text_io::trim(after)) ||
        body == std::string_view::npos || !always_runs(text, at)) {
        return false;
    }
    const std::string_view branch = after.substr(body, after.find("{%", body) - body);
    return branch.find("action_raise_error") != std::string_view::npos;
}

} // namespace

// parse_macro_params — extract Klipper gcode_macro parameters from template

std::vector<MacroParam> helix::parse_macro_params(const std::string& gcode_template) {
    std::vector<MacroParam> result;
    std::map<std::string, Reads> reads;
    const std::string_view text = gcode_template;

    // Match params.NAME, params['NAME'], params["NAME"], params.get('NAME'...)
    // Optional trailing |default(VALUE) or | default(VALUE)
    helix::Regex param_re(
        R"RE(params\.get\(\s*['"]([A-Za-z_][A-Za-z0-9_]*)['"]|params\.([A-Za-z_][A-Za-z0-9_]*)|params\['([A-Za-z_][A-Za-z0-9_]*)'\]|params\["([A-Za-z_][A-Za-z0-9_]*)"\])RE");

    auto it = helix::RegexIterator(gcode_template, param_re);
    auto end = helix::RegexIterator();

    for (; it != end; ++it) {
        const auto& match = *it;
        const std::string_view before = text.substr(0, match.position());
        std::string_view rest = text.substr(match.end());
        const bool by_get = match[1].matched;
        if (match[2].matched && !rest.empty() && rest.front() == '(') {
            continue; // a method of params, such as items()
        }

        std::string name;
        for (int group = 1; group <= 4; ++group) {
            if (match[group].matched)
                name = match[group].str();
        }
        name = helix::text_io::to_upper(name);
        const bool first = reads.find(name) == reads.end();
        Reads& of_name = reads[name];

        std::optional<std::string_view> default_text;
        if (by_get) {
            // A missing one is None there, which every filter accepts.
            const auto arguments = to_closing_parenthesis(rest);
            const std::string_view value =
                arguments ? helix::text_io::trim(*arguments) : std::string_view{};
            if (!value.empty() && value.front() == ',') {
                default_text = value.substr(1);
                of_name.add(Read::Guards);
            }
        } else {
            default_text = default_filter_argument(rest);
            of_name.add(text, match.position(), match.end(), true);
            if (const auto variable = copied_to(before, rest); !variable.empty()) {
                add_variable_reads(text, match.end(), variable, always_runs(text, match.position()),
                                   of_name);
            }
        }
        if (!first) {
            continue;
        }

        MacroParam param;
        param.name = name;
        if (default_text) {
            std::string_view value = helix::text_io::trim(*default_text);
            param.default_kind = classify_default(value);
            if (param.default_kind == MacroDefaultKind::Literal && is_quoted_string(value)) {
                value = value.substr(1, value.size() - 2);
            }
            param.default_value = std::string(value);
        }

        result.push_back(std::move(param));
    }

    // Second pass: catch {% if 'NAME' in params %} / {% if "NAME" in params %}
    // Also matches 'not in params'. Skips names already found by dot/bracket access.
    helix::Regex in_params_re(
        R"RE((?:'([A-Za-z_][A-Za-z0-9_]*)'|"([A-Za-z_][A-Za-z0-9_]*)")\s+(?:not\s+)?in\s+params)RE");

    auto it2 = helix::RegexIterator(gcode_template, in_params_re);
    for (; it2 != end; ++it2) {
        const auto& match = *it2;

        std::string name;
        if (match[1].matched)
            name = match[1].str();
        else if (match[2].matched)
            name = match[2].str();

        name = helix::text_io::to_upper(name);

        const bool first = reads.find(name) == reads.end();
        Reads& of_name = reads[name];
        of_name.add(Read::Guards);
        of_name.refused_by_macro =
            of_name.refused_by_macro || raises_when_missing(text, match.position(), match.end());
        if (first) {
            // No default value extractable from conditional checks
            result.push_back({name, ""});
        }
    }

    for (MacroParam& param : result) {
        param.wanted = reads[param.name].wanted();
        param.required = reads[param.name].required();
    }
    return result;
}

bool helix::selects_tool(const MacroParam& param) {
    if (param.is_variable || param.default_kind != MacroDefaultKind::Literal ||
        param.default_value != "0") {
        return false;
    }
    for (const char* name : {"T", "TOOL", "TOOLHEAD", "HEAD", "EXTRUDER"}) {
        if (param.name == name) {
            return true;
        }
    }
    return false;
}

std::map<std::string, std::string>
helix::parse_raw_macro_params(const std::string& raw_text, std::vector<std::string>* rejected) {
    std::map<std::string, std::string> result;
    size_t pos = 0;
    while (pos < raw_text.size()) {
        while (pos < raw_text.size() && std::isspace(static_cast<unsigned char>(raw_text[pos])))
            ++pos;
        if (pos >= raw_text.size())
            break;
        size_t end = raw_text.find_first_of(" \t\n\r", pos);
        if (end == std::string::npos)
            end = raw_text.size();
        std::string token = raw_text.substr(pos, end - pos);
        pos = end;
        auto eq = token.find('=');
        if (eq == std::string::npos || eq == 0) {
            if (rejected)
                rejected->push_back(token);
            continue;
        }
        std::string key = token.substr(0, eq);
        key = helix::text_io::to_upper(key);
        result[key] = token.substr(eq + 1);
    }
    return result;
}

std::string helix::format_raw_macro_params(const std::map<std::string, std::string>& values) {
    std::string text;
    for (const auto& [key, value] : values) {
        if (!text.empty())
            text += ' ';
        text += key;
        text += '=';
        text += value;
    }
    return text;
}
